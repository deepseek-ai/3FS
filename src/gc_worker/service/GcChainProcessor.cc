#include "GcChainProcessor.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/xlog.h>
#include <limits>
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/md5.h>
#include <set>

#include "GcAccessStats.h"
#include "GcBlobIndex.h"
#include "GcRules.h"
#include "GcTopK.h"
#include "client/kvcache/KvCacheKey.h"
#include "common/monitor/Recorder.h"

namespace hf3fs::gc_worker::server {
namespace {

monitor::ValueRecorder gcOldestBlobAge{"gc_worker.oldest_blob_age", std::nullopt, /*resetWhenCollect=*/false};
monitor::ValueRecorder gcChainUsageRatio{"gc_worker.chain_usage_ratio", std::nullopt, /*resetWhenCollect=*/false};
monitor::CountRecorder gcScannedBlobCount{"gc_worker.scanned_blob_count"};
monitor::CountRecorder gcDeletedBlobCount{"gc_worker.deleted_blob_count"};
monitor::CountRecorder gcDeletedBlobSize{"gc_worker.deleted_blob_size"};
monitor::DistributionRecorder gcEvictedBlobAge{"gc_worker.evicted_blob_age"};
monitor::DistributionRecorder gcEvictedBlobAccessCount{"gc_worker.evicted_blob_access_count"};

monitor::OperationRecorder gcProcessChainRecorder{"gc_worker.process_chain"};
monitor::OperationRecorder gcListBlobsRecorder{"gc_worker.list_blobs"};
monitor::OperationRecorder gcMergeAccessTimesRecorder{"gc_worker.merge_access_times"};
monitor::OperationRecorder gcEvictRecorder{"gc_worker.evict"};
monitor::DistributionRecorder gcAccessTimeGapSec{"gc_worker.access_time_gap_sec"};
monitor::OperationRecorder gcListBlobsRpcRecorder{"gc_worker.list_blobs_rpc"};
monitor::OperationRecorder gcRemoveRpcRecorder{"gc_worker.remove_rpc"};
monitor::CountRecorder gcRemoveFailedBlobCount{"gc_worker.remove_failed_blob_count"};
monitor::OperationRecorder gcScanAndGcRecorder{"gc_worker.scan_and_gc"};
monitor::OperationRecorder gcScanAndGcRpcRecorder{"gc_worker.scan_and_gc_rpc"};
monitor::CountRecorder gcScanAndGcProcessed{"gc_worker.scan_and_gc_processed"};
monitor::CountRecorder gcScanAndGcSkipped{"gc_worker.scan_and_gc_skipped"};
monitor::CountRecorder gcScanAndGcFailed{"gc_worker.scan_and_gc_failed"};
monitor::CountRecorder gcDeleteBoostTriggered{"gc_worker.delete_boost_triggered"};

/// Sort a GcTableStats vector by table name (for stable display ordering).
void sortTableStats(std::vector<gc_worker::GcTableStats> &stats) {
  std::sort(stats.begin(), stats.end(), [](const auto &a, const auto &b) { return a.table < b.table; });
}

/// Build a sorted GcTableStats vector from a per-table map of GcTableStats.
/// The map key is the table name (duplicated in GcTableStats::table).
std::vector<gc_worker::GcTableStats> collectTableStats(
    const robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &accum) {
  std::vector<gc_worker::GcTableStats> stats;
  stats.reserve(accum.size());
  for (const auto &[table, ts] : accum) {
    stats.push_back(ts);
    for (auto &hotspot : stats.back().hotspots) {
      hotspot.root = kvcache::displayKey(hotspot.root);  // display-friendly root (e.g. "abc...xyz") for UI and logging
    }
  }
  sortTableStats(stats);
  return stats;
}

std::vector<String> effectiveTablesForStatsAndRules(const std::vector<String> &tables, const GcWorkerConfig &config) {
  std::set<String> effectiveTables(tables.begin(), tables.end());
  for (const auto &tableMapping : config.virtual_table_mappings()) {
    if (!tableMapping.virtual_table_name().empty()) {
      effectiveTables.insert(tableMapping.virtual_table_name());
    }
  }
  return std::vector<String>(effectiveTables.begin(), effectiveTables.end());
}

uint32_t rawUserIdBucket(const std::string &rawUserId) {
  std::array<unsigned char, MD5_DIGEST_LENGTH> digest{};
  MD5(reinterpret_cast<const unsigned char *>(rawUserId.data()), rawUserId.size(), digest.data());

  // Python int(hashlib.md5(uid).hexdigest(), 16) % 8192 is the low
  // 13 bits of the big-endian digest integer.
  return ((uint32_t{digest[MD5_DIGEST_LENGTH - 2]} << 8) | uint32_t{digest[MD5_DIGEST_LENGTH - 1]}) % 8192;
}

bool bucketRangeContains(uint32_t begin, uint32_t end, uint32_t bucket) {
  return begin < end && begin <= bucket && bucket < end;
}

bool anyPrefixMatches(const std::vector<String> &prefixes, const std::string &user) {
  for (const auto &prefix : prefixes) {
    if (!prefix.empty() && user.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// DeleteBoostPlan — adaptive delete batch size and concurrency
// ---------------------------------------------------------------------------

DeleteBoostPlan DeleteBoostPlan::make(uint32_t baseBatchSize,
                                      uint64_t deleteCandidateSize,
                                      uint64_t evictSizeLimit,
                                      const GcDeleteBoostConfig &config) {
  DeleteBoostPlan plan;
  plan.batchSize = std::max<size_t>(1, baseBatchSize);
  // The budget comparison also guards a zero (unlimited) limit: without a limit
  // there is no backlog threshold to compare against, so boost stays off.
  plan.active = config.enable() && evictSizeLimit > 0 && deleteCandidateSize > evictSizeLimit;
  if (plan.active) {
    plan.concurrency = std::max<uint32_t>(1, config.max_concurrency());
    plan.maxBatchRatio = std::max(1.0, config.max_batch_ratio());
    plan.evictSizeLimitMultiplier = std::max(1.0, config.evict_size_limit_multiplier());
    // Scale deletion gradually with the backlog instead of ramping up wave by
    // wave: the ratio of delete candidates to the per-round budget (capped at
    // max_batch_ratio) enlarges the base batch size.  A chain that is far over
    // budget therefore deletes at most max_batch_ratio times the base batch size,
    // and the batch size stays stable across the waves of one round.
    auto ratio = static_cast<double>(deleteCandidateSize) / static_cast<double>(evictSizeLimit);
    ratio = std::min(ratio, plan.maxBatchRatio);
    plan.batchSize = std::max(plan.batchSize, static_cast<size_t>(static_cast<double>(plan.batchSize) * ratio));
  }
  return plan;
}

uint64_t DeleteBoostPlan::effectiveEvictSizeLimit(uint64_t baseLimit) const {
  if (baseLimit == 0 || evictSizeLimitMultiplier <= 1.0) {
    return baseLimit;
  }
  auto scaled = static_cast<long double>(baseLimit) * evictSizeLimitMultiplier;
  constexpr auto maxLimit = std::numeric_limits<uint64_t>::max();
  if (scaled >= static_cast<long double>(maxLimit)) {
    return maxLimit;
  }
  return static_cast<uint64_t>(scaled);
}

// ---------------------------------------------------------------------------
// DeleteBatchWindowPlan — time-of-day delete batch size
// ---------------------------------------------------------------------------

namespace {

/// Minute of day (0..1439) in the host's local time zone.
uint32_t localMinuteOfDay(UtcTime now) {
  auto local = fmt::localtime(static_cast<std::time_t>(now.toSeconds()));
  return static_cast<uint32_t>(local.tm_hour) * 60 + static_cast<uint32_t>(local.tm_min);
}

}  // namespace

DeleteBatchWindowPlan DeleteBatchWindowPlan::make(UtcTime now, const GcDeleteBatchWindowConfig &config) {
  DeleteBatchWindowPlan plan;
  if (!config.enable()) {
    return plan;
  }
  // Both fields are validated when the config is loaded or hot-updated; a
  // malformed value can only come from a future default, so stay inactive.
  auto start = parseClockMinute(config.start_time());
  auto end = parseClockMinute(config.end_time(), /*allowEndOfDay=*/true);
  if (!start || !end || *start == *end) {
    return plan;
  }
  auto minute = localMinuteOfDay(now);
  // Inclusive start, exclusive end; start > end wraps over midnight.
  plan.active = *start < *end ? (minute >= *start && minute < *end) : (minute >= *start || minute < *end);
  if (plan.active) {
    plan.multiplier = config.multiplier();
  }
  return plan;
}

uint32_t DeleteBatchWindowPlan::effectiveBatchSize(uint32_t baseBatchSize) const {
  auto factor = active ? static_cast<uint64_t>(std::max<uint32_t>(1, multiplier)) : 1ULL;
  auto scaled = static_cast<uint64_t>(baseBatchSize) * factor;
  scaled = std::min<uint64_t>(scaled, std::numeric_limits<uint32_t>::max());
  return static_cast<uint32_t>(std::max<uint64_t>(scaled, 1));
}

uint32_t GcChainProcessor::effectiveDeleteBatchSize(UtcTime now) const {
  return DeleteBatchWindowPlan::make(now, config_.gc_delete_batch_window())
      .effectiveBatchSize(static_cast<uint32_t>(config_.gc_delete_batch_size()));
}

// ---------------------------------------------------------------------------
// Helpers: reportStatus and recordError
// ---------------------------------------------------------------------------

void GcChainProcessor::reportStatus() {
  if (ctx_.chainStatus) {
    ctx_.chainStatus->withWLock([&](auto &s) { s = current_; });
  }
}

void GcChainProcessor::recordError(String message) {
  XLOGF(ERR, "GcChainProcessor: chain {} error: {}", current_.chainId, message);
  current_.lastError = std::move(message);
  current_.lastErrorTime = UtcClock::now();
  reportStatus();
}

// ---------------------------------------------------------------------------
// processChain — orchestrates the three phases
// ---------------------------------------------------------------------------

CoTask<void> GcChainProcessor::processChain(flat::ChainId chainId, uint64_t capacityLimit) {
  auto processChainGuard = gcProcessChainRecorder.record();
  scanNow_ = UtcClock::now();
  // Build an AccessTimestamp with both primary and secondary set to the scan
  // start time (seconds).  Passed as maxAccessTimestamp to conditional remove:
  // any access (read or check) after this point causes the delete to be rejected.
  auto scanSec = static_cast<uint32_t>(scanNow_.toSeconds());
  scanAccessTimestamp_ = storage::AccessTimestamp((uint64_t{scanSec} << 32) | uint64_t{scanSec});

  // Inherit the previous round's summary so that fields like totalBlobs,
  // totalSize, and tableStats remain visible until the current round
  // overwrites them.  This means between rounds the status reflects a mix
  // of old and new data, but callers always see non-zero metrics.
  if (ctx_.chainStatus) {
    ctx_.chainStatus->withRLock([&](const auto &s) { current_ = s; });
  }
  previousTables_.clear();
  for (const auto &stats : current_.tableStats) previousTables_.push_back(stats.table);

  // Update identity and phase fields for the new round.
  // Clear previous error so that a successful round does not carry stale errors.
  current_.chainId = chainId;
  current_.capacityLimit = capacityLimit;
  current_.state = gc_worker::GcChainState::LISTING;
  current_.scanStartTime = scanNow_;
  current_.lastError.clear();
  current_.lastErrorTime = UtcTime{};
  // Boost state describes only the round that just ran; clear it until Phase 3
  // re-evaluates the eviction backlog.
  current_.deleteBoostActive = false;
  current_.deleteBoostBatchSize = 0;
  current_.deleteBoostConcurrency = 0;
  current_.deleteBoostEvictSizeLimit = 0;
  current_.deleteBoostMaxBatchRatio = 0;
  reportStatus();

  // --- Phase 1: List all blobs from head target (across all tables). ---
  BlobEntries allBlobs;
  uint64_t totalSize = 0;
  robin_hood::unordered_map<std::string, gc_worker::GcTableStats> tableAccum;

  listStart_ = RelativeTime::now();
  bool ok;
  {
    auto listGuard = gcListBlobsRecorder.record();
    ok = co_await listBlobsFromHead(chainId, allBlobs, totalSize, tableAccum);
    if (ok) {
      listGuard.succ();
    }
  }
  current_.lastListDurationMs = (RelativeTime::now() - listStart_).asMs().count();

  if (!ok) {
    current_.state = gc_worker::GcChainState::IDLE;
    current_.lastGcTime = UtcClock::now();
    reportStatus();
    co_return;
  }

  // --- Phase 1b: Scan and clean up residual GcChunks on this chain. ---
  {
    auto scanGcGuard = gcScanAndGcRecorder.record();
    co_await scanAndGcOnChain(chainId);
    scanGcGuard.succ();
  }

  current_.totalBlobs = allBlobs.size();
  current_.totalSize = totalSize;

  // Keep the previous table statistics visible until replica metadata has been
  // merged. Phase 1 only stages counts, sizes and hotspot membership.
  reportStatus();

  // --- Phase 2: Merge access timestamps from other serving targets. ---
  current_.state = gc_worker::GcChainState::MERGING;
  reportStatus();
  mergeStart_ = RelativeTime::now();
  bool mergeSucceeded = true;
  {
    auto mergeGuard = gcMergeAccessTimesRecorder.record();
    mergeSucceeded = co_await mergeAccessTimesFromOtherTargets(chainId, allBlobs);
    if (mergeSucceeded) {
      mergeGuard.succ();
    }
  }
  current_.lastMergeDurationMs = (RelativeTime::now() - mergeStart_).asMs().count();
  reportStatus();

  if (config_.abort_on_merge_failure() && !mergeSucceeded) {
    XLOGF(WARN,
          "GcChainProcessor: chain {} aborting GC due to merge failure (abort_on_merge_failure enabled)",
          chainId);
    current_.state = gc_worker::GcChainState::IDLE;
    current_.lastGcTime = UtcClock::now();
    recordError("Merge phase failed: unable to retrieve access time from non-head targets");
    reportStatus();
    reportOldestAccessTime(chainId);
    processChainGuard.succ();
    co_return;
  }

  // --- Phase 3: Compute merged statistics, then evaluate eviction rules. ---
  // Scan-only rounds need the same replica-aware statistics as eviction rounds.
  computeAccessStats(allBlobs, scanNow_, config_.secondary_ts_valid_duration(), tableAccum);
  current_.tableStats = collectTableStats(tableAccum);
  if (!config_.enable_evict()) {
    XLOGF(INFO,
          "GcChainProcessor: chain {} totalSize={}, limit={}, but eviction is disabled",
          chainId,
          totalSize,
          capacityLimit);
    current_.state = gc_worker::GcChainState::IDLE;
    current_.lastGcTime = UtcClock::now();
    reportStatus();
    reportOldestAccessTime(chainId);
    processChainGuard.succ();
    co_return;
  }

  current_.state = gc_worker::GcChainState::EVICTING;
  current_.lastGcStartTime = UtcClock::now();
  gcStart_ = RelativeTime::now();
  reportStatus();

  EvictResult evict;
  {
    auto evictGuard = gcEvictRecorder.record();
    evict = co_await evictByRules(chainId, allBlobs, capacityLimit, tableAccum);
    evictGuard.succ();
  }

  current_.lastGcDurationMs = (RelativeTime::now() - gcStart_).asMs().count();

  // --- Populate final status fields and mark idle. ---
  current_.state = gc_worker::GcChainState::IDLE;
  evict.applyTo(current_);
  current_.lastGcTime = UtcClock::now();
  reportStatus();
  reportOldestAccessTime(chainId);
  processChainGuard.succ();
}

// ---------------------------------------------------------------------------
// reportOldestAccessTime — push oldest retained access time per table
// ---------------------------------------------------------------------------

void GcChainProcessor::reportOldestAccessTime(flat::ChainId chainId) {
  auto now = UtcClock::now();
  auto chainStr = fmt::to_string(uint32_t(chainId));
  std::set<String> reportedTables;
  for (const auto &ts : current_.tableStats) {
    auto tagSet = monitor::TagSet{{monitor::TagKey::kInstance, chainStr}, {monitor::TagKey::kTag, ts.table}};
    auto ageSec = (ts.oldestAccessTime != UtcTime{} && now > ts.oldestAccessTime)
                      ? (now.toSeconds() - ts.oldestAccessTime.toSeconds())
                      : 0;
    gcOldestBlobAge.set(ageSec, tagSet);
    reportedTables.insert(ts.table);
  }
  auto knownTables = effectiveTablesForStatsAndRules(tables_, config_);
  knownTables.insert(knownTables.end(), previousTables_.begin(), previousTables_.end());
  for (const auto &table : knownTables) {
    if (reportedTables.count(table) == 0) {
      gcOldestBlobAge.set(0, monitor::TagSet{{monitor::TagKey::kInstance, chainStr}, {monitor::TagKey::kTag, table}});
    }
  }

  // Report per-chain usage ratio (totalSize / capacityLimit), scaled to
  // permille (0–1000) for 3 decimal places.  E.g. 857 means 85.7%.
  int64_t ratioPermille = 0;
  if (current_.capacityLimit > 0) {
    ratioPermille = static_cast<int64_t>(static_cast<double>(current_.totalSize) / current_.capacityLimit * 1000);
  }
  gcChainUsageRatio.set(ratioPermille, monitor::TagSet{{monitor::TagKey::kInstance, chainStr}});
}

// ---------------------------------------------------------------------------
// clearMetrics — zero out per-chain metrics for non-head chains
// ---------------------------------------------------------------------------

void GcChainProcessor::clearMetrics(flat::ChainId chainId, const std::vector<String> &tables) {
  auto chainStr = fmt::to_string(uint32_t(chainId));
  gcChainUsageRatio.set(0, monitor::TagSet{{monitor::TagKey::kInstance, chainStr}});
  for (const auto &table : tables) {
    gcOldestBlobAge.set(0, monitor::TagSet{{monitor::TagKey::kInstance, chainStr}, {monitor::TagKey::kTag, table}});
  }
}

// ---------------------------------------------------------------------------
// Phase 1: List all blobs from the head target (across all tables)
// ---------------------------------------------------------------------------

CoTask<bool> GcChainProcessor::listBlobsFromHead(
    flat::ChainId chainId,
    BlobEntries &allBlobs,
    uint64_t &totalSize,
    robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &tableAccum) {
  if (config_.skip_list_on_syncing_disk()) {
    auto servingTargets = locator_.getServingTargetIds(chainId);
    if (!servingTargets.empty() && locator_.isTargetOnSyncingDisk(servingTargets[0])) {
      XLOGF(INFO,
            "GcChainProcessor: chain {} head target is on a disk with syncing chain, skipping listBlobs",
            chainId);
      co_return false;
    }
  }

  uint32_t batchSize = config_.gc_list_batch_size();
  auto topk = config_.hotspot_topk();

  // Keep root and hotspot state for one physical table at a time. Unknown-table
  // pages are ordered by physical key, so a table can span pages but cannot recur
  // after the scan has moved to another table.
  struct RootInfo {
    uint64_t blobCount = 0;
    uint64_t totalSize = 0;
    std::string user;
  };
  struct VirtualTableMapping {
    std::string virtualTable;
    std::vector<String> userIdPrefixes;
    uint32_t rawUserIdBucketBegin;
    uint32_t rawUserIdBucketEnd;
    std::string userType;
  };
  std::string table;
  bool isUndefinedTable = false;
  size_t physicalTableAllBlobsStart = 0;
  robin_hood::unordered_map<std::string, std::unordered_map<std::string, RootInfo>> rootCountsByMappedTable;
  robin_hood::unordered_map<std::string, size_t> mappedTableBlobCount;
  std::vector<VirtualTableMapping> virtualTableMappings;

  auto startPhysicalTable = [&](const std::string &physicalTable, bool undefined) {
    table = physicalTable;
    isUndefinedTable = undefined;
    physicalTableAllBlobsStart = allBlobs.size();
    rootCountsByMappedTable.clear();
    mappedTableBlobCount.clear();
    virtualTableMappings.clear();
    // Preserve unknown physical table names in statistics. Virtual mappings
    // continue to apply to the configured tables from which they are derived.
    if (!isUndefinedTable) {
      for (const auto &tableMapping : config_.virtual_table_mappings()) {
        auto &source_tables = tableMapping.source_table_names();
        if (std::find(source_tables.begin(), source_tables.end(), table) != source_tables.end()) {
          virtualTableMappings.push_back(VirtualTableMapping{tableMapping.virtual_table_name(),
                                                             tableMapping.user_id_prefixes(),
                                                             tableMapping.raw_user_id_bucket_begin(),
                                                             tableMapping.raw_user_id_bucket_end(),
                                                             tableMapping.user_type()});
        }
      }
    }
  };

  auto collectBlob = [&](kvcache::KvBlobInfo &blobInfo) {
    // Resolve user and virtual table mapping first, so that all subsequent
    // statistics and hotspot computation use the effective (possibly virtual)
    // table name.
    auto user = std::string{};
    auto userType = UserType::UNKNOWN;
    auto userIt = blobInfo.meta.userAttrs.find("user");
    if (userIt != blobInfo.meta.userAttrs.end()) {
      user = userIt->second;
    }
    auto rawUserId = std::string{};
    auto rawUserIdIt = blobInfo.meta.userAttrs.find("uid");
    if (rawUserIdIt != blobInfo.meta.userAttrs.end()) {
      rawUserId = rawUserIdIt->second;
    }
    auto mappedTable = table;
    auto userTypeIt = blobInfo.meta.userAttrs.find("usertype");
    if (userTypeIt != blobInfo.meta.userAttrs.end()) {
      if (userTypeIt->second == "WEB") {
        userType = UserType::WEB;
      } else if (userTypeIt->second == "API") {
        userType = UserType::API;
      }
    }
    auto rawUserType = std::string{};
    auto rawUserTypeIt = blobInfo.meta.userAttrs.find("utype");
    if (rawUserTypeIt != blobInfo.meta.userAttrs.end()) {
      rawUserType = rawUserTypeIt->second;
    }
    if (!user.empty() || !rawUserId.empty() || !rawUserType.empty()) {
      for (const auto &mapping : virtualTableMappings) {
        auto hasPrefixCondition = !mapping.userIdPrefixes.empty();
        auto hasBucketCondition = mapping.rawUserIdBucketBegin < mapping.rawUserIdBucketEnd;
        auto hasUserTypeCondition = !mapping.userType.empty();
        if (!hasPrefixCondition && !hasBucketCondition && !hasUserTypeCondition) {
          continue;
        }
        auto prefixMatched = !hasPrefixCondition || anyPrefixMatches(mapping.userIdPrefixes, user);
        auto bucketMatched =
            !hasBucketCondition ||
            (!rawUserId.empty() &&
             bucketRangeContains(mapping.rawUserIdBucketBegin, mapping.rawUserIdBucketEnd, rawUserIdBucket(rawUserId)));
        auto userTypeMatched = !hasUserTypeCondition || (mapping.userType == rawUserType);
        if (prefixMatched && bucketMatched && userTypeMatched) {
          mappedTable = mapping.virtualTable;
        }
      }
    }

    BlobEntry entry;
    entry.table = mappedTable;
    entry.physicalTable = table;
    entry.isUndefinedTable = isUndefinedTable;
    entry.blobKey = std::move(blobInfo.key);
    entry.size = blobInfo.meta.length;
    entry.etag = std::move(blobInfo.meta.etag);
    entry.storageType = blobInfo.meta.storageType;
    entry.ecGroups = std::move(blobInfo.meta.ec_groups);
    entry.chainId = blobInfo.chainId;
    entry.accessTimestamp = blobInfo.meta.accessTimestamp;
    entry.createTime = blobInfo.meta.createTime;
    entry.accessCount = blobInfo.meta.accessCount;
    entry.depth = blobInfo.meta.depth;
    entry.userType = userType;
    totalSize += entry.size;
    {
      auto it = blobInfo.meta.userAttrs.find("type");
      if (it != blobInfo.meta.userAttrs.end()) {
        entry.blobType = it->second == "block" ? BlobType::BLOCK : BlobType::STATE;
      } else {
        entry.blobType = (entry.depth == 0 && entry.size > 3_MB) ? BlobType::STATE : BlobType::BLOCK;
      }
    }

    // Stage counts and sizes by effective table. Access-dependent statistics
    // must wait until Phase 3 so they include metadata from all replicas.
    auto &ts = tableAccum[mappedTable];
    if (ts.table.empty()) {
      ts.table = mappedTable;
    }
    ts.totalSize += entry.size;
    ts.blobCount++;
    ts.blobCountBySize[entry.size]++;
    // Track root-level stats for hotspot computation (keyed by mapped table).
    if (topk > 0) {
      auto &rc = rootCountsByMappedTable[mappedTable][entry.blobKey.root];
      if (rc.blobCount == 0) {
        rc.user = user;
      }
      rc.blobCount++;
      rc.totalSize += entry.size;
    }

    allBlobs.push_back(std::move(entry));
    mappedTableBlobCount[mappedTable]++;
  };

  auto finishPhysicalTable = [&] {
    for (const auto &[mt, count] : mappedTableBlobCount) {
      gcScannedBlobCount.addSample(count, monitor::TagSet{{monitor::TagKey::kTag, mt}});
    }

    // Compute per-mapped-table hotspot top-K, ranked by totalSize descending.
    for (const auto &[mappedTable, rootCounts] : rootCountsByMappedTable) {
      if (topk == 0 || rootCounts.empty()) {
        continue;
      }

      auto sorted = selectTopK(rootCounts, topk, [](const auto &a, const auto &b) {
        return a.second.totalSize > b.second.totalSize;
      });
      auto k = sorted.size();

      // Preserve each blob's hotspot index while the physical table is known.
      // Different physical tables may map the same root to one effective table;
      // their hotspot samples must remain separate when finalized in Phase 3.
      auto &ts = tableAccum[mappedTable];
      robin_hood::unordered_map<std::string, size_t> topkRoots;
      for (size_t i = 0; i < k; i++) {
        topkRoots[sorted[i]->first] = ts.hotspots.size() + i;
      }

      for (size_t bi = physicalTableAllBlobsStart; bi < allBlobs.size(); bi++) {
        auto &entry = allBlobs[bi];
        if (entry.table != mappedTable) {
          continue;
        }
        auto rit = topkRoots.find(entry.blobKey.root);
        if (rit != topkRoots.end()) {
          entry.hotspotIndex = rit->second;
        }
      }

      for (size_t i = 0; i < k; i++) {
        gc_worker::HotspotEntry e;
        e.root = sorted[i]->first;
        e.blobCount = sorted[i]->second.blobCount;
        e.totalSize = sorted[i]->second.totalSize;
        e.user = sorted[i]->second.user;

        ts.hotspots.push_back(std::move(e));
      }
    }
  };

  auto canContinue = [&] {
    if (ctx_.isStopping()) return false;
    if (!locator_.isGcOwnerLocal(chainId)) {
      XLOGF(INFO, "GcChainProcessor: chain {} GC ownership moved away during listing, aborting", chainId);
      return false;
    }
    return true;
  };

  for (const auto &configuredTable : tables_) {
    startPhysicalTable(configuredTable, false);
    std::optional<kvcache::ListCursor> cursor;
    do {
      if (!canContinue()) co_return false;
      auto listRpcGuard = gcListBlobsRpcRecorder.record();
      auto page = co_await kvCacheClient_.listBlobs(table, chainId, cursor, batchSize);
      if (!page) {
        recordError(fmt::format("listBlobs({}, {}) failed: {}", table, chainId, page.error()));
        co_return false;
      }
      listRpcGuard.succ();
      for (auto &blob : page->blobs) collectBlob(blob);
      cursor = std::move(page->nextCursor);
      if (cursor) co_await folly::coro::sleep(std::chrono::milliseconds(1));
    } while (cursor);
    finishPhysicalTable();
  }

  std::optional<kvcache::ListCursor> cursor;
  bool haveUnknownTable = false;
  do {
    if (!canContinue()) co_return false;
    auto listRpcGuard = gcListBlobsRpcRecorder.record();
    auto page = co_await kvCacheClient_.listUnknownTableBlobs(chainId, cursor, batchSize);
    if (!page) {
      recordError(fmt::format("listUnknownTableBlobs({}) failed: {}", chainId, page.error()));
      co_return false;
    }
    listRpcGuard.succ();
    for (auto &entry : page->blobs) {
      if (!haveUnknownTable || entry.tableName != table) {
        if (haveUnknownTable) finishPhysicalTable();
        startPhysicalTable(entry.tableName, true);
        haveUnknownTable = true;
      }
      collectBlob(entry.blob);
    }
    // An empty complement range can still lead to another unknown table.
    cursor = std::move(page->nextCursor);
    if (cursor) co_await folly::coro::sleep(std::chrono::milliseconds(1));
  } while (cursor);
  if (haveUnknownTable) finishPhysicalTable();

  co_return true;
}

// ---------------------------------------------------------------------------
// Phase 3: Single-pass rule-based eviction
//
// Sort blobs by evictAge ascending (youngest first).  Walk through once:
// for each blob, check whether ALL matching rules permit its retention:
// STATE idle-time limits and remaining capacity must both be satisfied.
// If yes → retain (deduct from every covering rule's budget).
// If no → mark for deletion.
//
// This single pass simultaneously builds per-table stats (tableStats) and
// the deletion list.
// ---------------------------------------------------------------------------

CoTask<EvictResult> GcChainProcessor::evictByRules(
    flat::ChainId chainId,
    BlobEntries &allBlobs,
    uint64_t capacityLimit,
    const robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &tableAccum) {
  // Resolve effective rules.
  // The implicit watermark retains its configured/virtual-table scope.
  // Undefined tables are governed only by explicit gc_rules entries.
  auto configuredRules = config_.gc_rules();
  {
    GcRuleConfig watermarkRule;
    watermarkRule.set_tables(effectiveTablesForStatsAndRules(tables_, config_));
    watermarkRule.set_capacity_ratio(config_.gc_watermark_ratio());
    configuredRules.insert(configuredRules.begin(), std::move(watermarkRule));
  }

  // Build rule objects (TableRule + RootRule).
  std::vector<std::unique_ptr<IGcRule>> rules;

  for (const auto &rule : configuredRules) {
    auto budget = static_cast<uint64_t>(capacityLimit * rule.capacity_ratio());
    rules.push_back(
        std::make_unique<TableRule>(robin_hood::unordered_set<std::string>(rule.tables().begin(), rule.tables().end()),
                                    budget,
                                    rule.user_type(),
                                    rule.state_max_idle_time(),
                                    scanNow_,
                                    config_.secondary_ts_valid_duration(),
                                    rule.match_undefined_tables()));
  }
  const auto tableRuleCount = rules.size();

  std::unique_ptr<PriorityCalculator> priority_calculator;
  auto configuredPriorityCalcRules = config_.priority_calc_rules();
  if (!configuredPriorityCalcRules.tables().empty()) {
    auto &tables = configuredPriorityCalcRules.tables();
    priority_calculator =
        std::make_unique<PriorityCalculator>(robin_hood::unordered_set<std::string>(tables.begin(), tables.end()),
                                             configuredPriorityCalcRules.reuse_rules());
  }

  // Aggregate configured-table root sizes from selected hotspot members.
  // This is an approximation (only top-k per table are included) but
  // sufficient for oversized-root eviction.
  std::unordered_map<std::string, uint64_t> chainRootSizes;
  for (const auto &entry : allBlobs) {
    if (!entry.isUndefinedTable && entry.hotspotIndex != BlobEntry::kNoHotspot) {
      chainRootSizes[entry.blobKey.root] += entry.size;
    }
  }

  auto evictThreshold = config_.hotspot_evict_threshold();
  size_t rootRuleCount = 0;
  if (evictThreshold > 0) {
    for (const auto &[root, size] : chainRootSizes) {
      if (size > evictThreshold) {
        rules.push_back(std::make_unique<RootRule>(root, evictThreshold));
        rootRuleCount += 1;
      }
    }
  }
  if (rootRuleCount > 0) {
    XLOGF(INFO,
          "GcChainProcessor: chain {} has {} oversized-root rules (budget={} bytes each)",
          chainId,
          rootRuleCount,
          evictThreshold);
  }

  // Compute evictAge (seconds) from the final merged accessTimestamp.
  // Large blobs (>= large_blob_threshold) get a negative age boost so they
  // appear younger and are less likely to be evicted.
  auto largeBlobThreshold = config_.large_blob_threshold();
  auto largeBlobBoostSec = config_.large_blob_age_boost().asSec().count();
  auto scanNowSec = scanNow_.toSeconds();
  for (auto &entry : allBlobs) {
    auto accessTime = latestAccessTime(entry.accessTimestamp, scanNow_, config_.secondary_ts_valid_duration());
    auto accessSec = accessTime.toSeconds();
    entry.evictAge = scanNowSec - accessSec;
    if (priority_calculator) {
      entry.priority = priority_calculator->calculate(entry);
    }
    if (largeBlobThreshold > 0 && entry.size >= largeBlobThreshold) {
      entry.evictAge -= largeBlobBoostSec;
    }
  }

  // Retain higher-priority, younger blobs first.
  std::sort(allBlobs.begin(), allBlobs.end());

  bool haveDeleteCandidates = false;
  uint64_t deleteCandidateSize = 0;
  std::vector<BlobChangeLog> blobChangeLog;

  // Single-pass: walk youngest-to-oldest, retain or mark for deletion.
  for (auto &entry : allBlobs) {
    if (ctx_.isStopping()) {
      break;
    }

    // Undefined tables are scan-only unless an explicit gc_rules entry selects
    // them. The implicit watermark and oversized-root policies retain their
    // configured-table scope.
    auto applicableRules = entry.isUndefinedTable ? std::span(rules).subspan(1, tableRuleCount - 1) : std::span(rules);
    bool canRetain = true;
    for (const auto &rule : applicableRules) {
      if (!rule->canRetain(entry)) {
        canRetain = false;
        break;
      }
    }

    if (ctx_.blobChangeLog && entry.createTime >= ctx_.lastWorkerGcTime &&
        entry.createTime < ctx_.currentWorkerGcTime) {
      // newly added blob
      blobChangeLog.push_back(BlobChangeLog{
          .blobKey = entry.blobKey.key,
          .table = entry.table,
          .eventTime = entry.createTime,
          .size = entry.size,
          .priority = entry.priority,
          .accessCount = entry.accessCount,
          .blobType = entry.blobType,
          .isEviction = false,
      });
    }

    if (canRetain) {
      for (const auto &rule : applicableRules) {
        rule->applyRetain(entry);
      }
    } else {
      entry.deleteCandidate = true;
      haveDeleteCandidates = true;
      deleteCandidateSize += entry.size;
    }
  }

  // Log rules that had evictions.
  for (const auto &rule : rules) {
    if (rule->remaining() < rule->budget()) {
      XLOGF(INFO,
            "GcChainProcessor: chain {} rule [{}] evicting: budget={}, used={}",
            chainId,
            rule->label(),
            rule->budget(),
            rule->budget() - rule->remaining());
    }
  }

  if (ctx_.blobChangeLog) {
    *ctx_.blobChangeLog = std::move(blobChangeLog);
  }

  if (!haveDeleteCandidates) {
    co_return EvictResult{};
  }

  // Off-peak rule: inside gc_delete_batch_window (host local time) each remove batch
  // carries multiplier times more blobs.  It scales the base batch size, so boost
  // mode scales the enlarged value as well.
  auto batchWindowPlan = DeleteBatchWindowPlan::make(UtcClock::now(), config_.gc_delete_batch_window());
  auto baseDeleteBatchSize = batchWindowPlan.effectiveBatchSize(static_cast<uint32_t>(config_.gc_delete_batch_size()));
  if (batchWindowPlan.active) {
    XLOGF(INFO,
          "GcChainProcessor: chain {} delete batch window active: window=[{}, {}), multiplier={}, batch_size={}",
          chainId,
          config_.gc_delete_batch_window().start_time(),
          config_.gc_delete_batch_window().end_time(),
          batchWindowPlan.multiplier,
          baseDeleteBatchSize);
  }

  // A chain that must delete more than its per-round eviction budget is a
  // backlog signal: boost deletion throughput so it reaches the budget sooner.
  auto boostPlan = DeleteBoostPlan::make(baseDeleteBatchSize,
                                         deleteCandidateSize,
                                         config_.gc_evict_size_limit_per_chain(),
                                         config_.gc_delete_boost());
  current_.deleteBoostActive = boostPlan.active;
  current_.deleteBoostBatchSize = boostPlan.active ? static_cast<uint32_t>(boostPlan.batchSize) : 0;
  current_.deleteBoostConcurrency = boostPlan.active ? static_cast<uint32_t>(boostPlan.concurrency) : 0;
  auto baseEvictSizeLimit = config_.gc_evict_size_limit_per_chain();
  auto boostedEvictSizeLimit = boostPlan.effectiveEvictSizeLimit(baseEvictSizeLimit);
  current_.deleteBoostEvictSizeLimit = boostPlan.active ? boostedEvictSizeLimit : 0;
  current_.deleteBoostMaxBatchRatio = boostPlan.active ? boostPlan.maxBatchRatio : 0;
  if (boostPlan.active) {
    gcDeleteBoostTriggered.addSample(1,
                                     monitor::TagSet{{monitor::TagKey::kInstance, fmt::to_string(uint32_t(chainId))}});
    auto batchRatio = static_cast<double>(deleteCandidateSize) / static_cast<double>(baseEvictSizeLimit);
    XLOGF(INFO,
          "GcChainProcessor: chain {} boost mode active: delete_candidates={} bytes > evict_size_limit={}, "
          "batch_ratio={:.2f} (cap {:.2f}), batch_size={}, concurrency={}, effective_evict_size_limit={}",
          chainId,
          deleteCandidateSize,
          baseEvictSizeLimit,
          std::min(batchRatio, boostPlan.maxBatchRatio),
          boostPlan.maxBatchRatio,
          boostPlan.batchSize,
          boostPlan.concurrency,
          boostedEvictSizeLimit);
  }

  EvictResult result;
  std::vector<BlobEntry *> pendingBatch;
  std::vector<CoTask<EvictResult>> inflight;
  uint64_t pendingBytes = 0;
  uint64_t inFlightBytes = 0;
  size_t batchSize = boostPlan.batchSize;
  const size_t concurrency = boostPlan.concurrency;
  bool stopDispatching = false;
  // True when dispatching stopped because the eviction budget is exhausted: the
  // full pending batch is then intentionally left for the next round.
  bool budgetHalted = false;

  auto mergeWave = [&](EvictResult wave) {
    result.evictedBlobs += wave.evictedBlobs;
    result.evictedSize += wave.evictedSize;
    result.skippedBlobs += wave.skippedBlobs;
  };

  for (auto &entry : allBlobs) {
    if (stopDispatching) break;
    if (ctx_.isStopping()) {
      stopDispatching = true;
      break;
    }
    if (!config_.enable_evict()) {
      stopDispatching = true;
      break;
    }
    if (!entry.deleteCandidate) continue;

    pendingBatch.push_back(&entry);
    pendingBytes += entry.size;
    if (pendingBatch.size() < batchSize) continue;

    // Keep the per-round eviction budget meaningful: do not start another batch
    // when this wave's candidates already exceed the remaining budget.  The
    // first batch of a wave is always allowed so a chain can make progress even
    // when one batch exceeds the whole budget.  Candidate bytes are an upper
    // bound on actually evicted bytes, so this errs on the safe side.
    auto evictSizeLimit = boostPlan.effectiveEvictSizeLimit(config_.gc_evict_size_limit_per_chain());
    if (evictSizeLimit > 0 && !inflight.empty() && result.evictedSize + inFlightBytes + pendingBytes > evictSizeLimit) {
      XLOGF(INFO,
            "GcChainProcessor: chain {} pausing delete dispatch: evicted={} + in_flight={} + pending={} > limit={}",
            chainId,
            result.evictedSize,
            inFlightBytes,
            pendingBytes,
            evictSizeLimit);
      budgetHalted = true;
      stopDispatching = true;
      break;
    }

    inflight.push_back(flushEvictBatch(chainId, std::move(pendingBatch)));
    pendingBatch.clear();
    inFlightBytes += pendingBytes;
    pendingBytes = 0;

    if (inflight.size() < concurrency) continue;

    // Complete wave: await every in-flight batch, then adapt to the outcome.
    mergeWave(co_await mergeEvictWaves(std::move(inflight)));
    inflight.clear();
    inFlightBytes = 0;

    // Read the limit again so hot-updated config takes effect between waves.
    auto limit = boostPlan.effectiveEvictSizeLimit(config_.gc_evict_size_limit_per_chain());
    if (limit > 0 && result.evictedSize >= limit) {
      XLOGF(INFO,
            "GcChainProcessor: chain {} reached evict size limit ({} >= {}), yielding",
            chainId,
            result.evictedSize,
            limit);
      budgetHalted = true;
      stopDispatching = true;
      break;
    }
  }

  // A pending partial batch is still dispatched on shutdown or when eviction is
  // disabled mid-round, but not when it was left behind for the next round
  // because the eviction budget is exhausted.
  if (!pendingBatch.empty() && !budgetHalted) {
    inflight.push_back(flushEvictBatch(chainId, std::move(pendingBatch)));
    pendingBatch.clear();
  }
  if (!inflight.empty()) {
    mergeWave(co_await mergeEvictWaves(std::move(inflight)));
    inflight.clear();
  }

  // Only successful deletes change retained statistics. Failed CAS operations,
  // per-chain size limits and shutdown can all leave deletion candidates alive.
  // Keep a row for every scanned table, including tables emptied in this round;
  // hotspot and reuse distributions continue to describe the pre-eviction scan.
  robin_hood::unordered_map<std::string, gc_worker::GcTableStats> retainedAccum;
  for (const auto &[table, scanned] : tableAccum) {
    auto &stats = retainedAccum[table];
    stats.table = table;
    stats.hotspots = scanned.hotspots;
    stats.reuseAgeDistribution = scanned.reuseAgeDistribution;
    stats.stateReuseAgeDistribution = scanned.stateReuseAgeDistribution;
    stats.accessCountDistribution = scanned.accessCountDistribution;
    stats.zeroAccessCountRatio = scanned.zeroAccessCountRatio;
    stats.accessCountSamples = scanned.accessCountSamples;
  }
  for (const auto &entry : allBlobs) {
    if (entry.removed) {
      // Collect confirmed evictions here, after all delete waves have joined.
      // Concurrent flushEvictBatch tasks must not append to the same vector.
      if (ctx_.blobChangeLog) {
        ctx_.blobChangeLog->push_back(BlobChangeLog{
            .blobKey = entry.blobKey.key,
            .table = entry.table,
            .eventTime = scanNow_,
            .size = entry.size,
            .priority = entry.priority,
            .accessCount = entry.accessCount,
            .blobType = entry.blobType,
            .isEviction = true,
        });
      }
      continue;
    }
    auto &stats = retainedAccum.at(entry.table);
    stats.totalSize += entry.size;
    stats.blobCount++;
    stats.blobCountBySize[entry.size]++;
    auto accessTime = latestAccessTime(entry.accessTimestamp, scanNow_, config_.secondary_ts_valid_duration());
    if (stats.blobCount == 1) {
      stats.oldestAccessTime = accessTime;
    } else {
      stats.oldestAccessTime = std::min(stats.oldestAccessTime, accessTime);
    }
    stats.newestAccessTime = std::max(stats.newestAccessTime, accessTime);
  }
  current_.tableStats = collectTableStats(retainedAccum);

  if (result.evictedBlobs > 0 || result.skippedBlobs > 0) {
    XLOGF(INFO,
          "GcChainProcessor: chain {} eviction done: evicted={}, evicted_size={}, skipped={}",
          chainId,
          result.evictedBlobs,
          result.evictedSize,
          result.skippedBlobs);
  }

  co_return result;
}

// ---------------------------------------------------------------------------
// flushEvictBatch — sends conditional removes grouped by table
// ---------------------------------------------------------------------------

CoTask<EvictResult> GcChainProcessor::flushEvictBatch(flat::ChainId chainId, std::vector<BlobEntry *> entries) {
  EvictResult result;
  // Group entries by physical table for the remove RPC. Metrics below are
  // still reported by the effective mapped table stored in BlobEntry::table.
  robin_hood::unordered_map<std::string, std::vector<BlobEntry *>> byTable;
  for (auto *e : entries) {
    byTable[e->physicalTable].push_back(e);
  }

  for (auto &[physicalTable, tableEntries] : byTable) {
    // Build KvBlobInfo vector for conditional remove.
    // Set accessTimestamp to the scan start time so removeConditionalImpl passes
    // it as maxAccessTimestamp.  If the blob was accessed (read or check) after the
    // scan started, the storage engine rejects the delete (accessTimestamp > max),
    // and the blob will be reconsidered in the next GC cycle.
    std::vector<kvcache::KvBlobInfo> targets;
    targets.reserve(tableEntries.size());
    for (auto *e : tableEntries) {
      // Rebuild a minimal KvCacheBlobMeta with only the fields consumed by
      // removeConditionalImpl: etag, storageType, ec_groups, and accessTimestamp.
      // ec_groups must be carried so the remove GcChunk records the correct
      // per-blob removingGroups; an empty ec_groups would make removeEC treat the
      // blob as implicit and clean the wrong (mapping-based) fragments, leaking the
      // per-blob EC fragments.
      // accessTimestamp is set to scanAccessTimestamp_ so the storage engine
      // rejects the delete if the blob was accessed after the scan started.
      kvcache::KvCacheBlobMeta meta;
      meta.etag = e->etag;
      meta.storageType = e->storageType;
      meta.ec_groups = e->ecGroups;
      meta.accessTimestamp = scanAccessTimestamp_;
      targets.push_back(kvcache::KvBlobInfo{e->blobKey, std::move(meta), e->chainId});
    }

    auto removeRpcGuard = gcRemoveRpcRecorder.record();
    auto removeResults = co_await kvCacheClient_.remove(physicalTable, std::span<kvcache::KvBlobInfo>{targets});
    removeRpcGuard.succ();

    robin_hood::unordered_map<std::string, std::pair<uint64_t, uint64_t>> deletedByMappedTable;

    for (size_t i = 0; i < removeResults.size(); i++) {
      auto *e = tableEntries[i];
      auto tableTag = monitor::TagSet{{monitor::TagKey::kTag, e->table}};
      if (removeResults[i]) {
        // Successfully removed.
        e->removed = true;
        result.evictedBlobs++;
        result.evictedSize += e->size;
        auto &[tableDeletedCount, tableDeletedSize] = deletedByMappedTable[e->table];
        tableDeletedCount++;
        tableDeletedSize += e->size;
        gcEvictedBlobAge.addSample(e->evictAge, tableTag);
        gcEvictedBlobAccessCount.addSample(e->accessCount, tableTag);
        ctx_.traceLogCb(GcWorkerEventTrace{
            .nodeId = ctx_.nodeId,
            .eventType = GcEventType::GC_DELETE,
            .chainId = chainId,
            .blobId = kvcache::blobKeyToChunkId(kvcache::makePhysicalKey(physicalTable, e->blobKey.key)),
            .numDeleted = 1,
            .etag = e->etag,
        });
      } else {
        // CAS mismatch (kStaleVersion) or other error — blob was modified since scan, skip.
        result.skippedBlobs++;
        gcRemoveFailedBlobCount.addSample(1, tableTag);
        XLOGF(ERR,
              "GcChainProcessor: chain {} table {} physicalTable {} blob {} skipped: {}",
              chainId,
              e->table,
              physicalTable,
              e->blobKey.key,
              removeResults[i].error());
      }
    }

    for (const auto &[mappedTable, deleted] : deletedByMappedTable) {
      auto tableTag = monitor::TagSet{{monitor::TagKey::kTag, mappedTable}};
      gcDeletedBlobCount.addSample(deleted.first, tableTag);
      gcDeletedBlobSize.addSample(deleted.second, tableTag);
    }
  }

  co_return result;
}

// ---------------------------------------------------------------------------
// mergeEvictWaves — await all batches of a wave and merge their results
// ---------------------------------------------------------------------------

CoTask<EvictResult> GcChainProcessor::mergeEvictWaves(std::vector<CoTask<EvictResult>> tasks) {
  auto waveResults = co_await folly::coro::collectAllRange(std::move(tasks));
  EvictResult merged;
  for (const auto &batch : waveResults) {
    merged.evictedBlobs += batch.evictedBlobs;
    merged.evictedSize += batch.evictedSize;
    merged.skippedBlobs += batch.skippedBlobs;
  }
  co_return merged;
}

// ---------------------------------------------------------------------------
// Phase 2: Merge access timestamps from non-head serving targets
// ---------------------------------------------------------------------------

CoTask<bool> GcChainProcessor::mergeAccessTimesFromOtherTargets(flat::ChainId chainId, BlobEntries &allBlobs) {
  auto servingTargets = locator_.getServingTargetIds(chainId);
  if (servingTargets.size() <= 1) {
    co_return servingTargets.size() == 1;  // A single head target already has complete metadata.
  }

  // Index existing entries without copying their physical keys. Entries stay
  // in place throughout merging; the index is destroyed before eviction sorts.
  GcBlobIndex blobIndex(allBlobs.size());
  for (auto &entry : allBlobs) {
    blobIndex.insert(&entry);
  }

  auto mergeBlob = [&](const std::string &table, const kvcache::KvBlobInfo &blobInfo) {
    auto *found = blobIndex.find({table, blobInfo.key.key});
    if (!found) {
      return;
    }
    auto &entry = *found;
    auto tableTag = monitor::TagSet{{monitor::TagKey::kTag, entry.table}};
    // Aggregate timestamps and access counts across replicas. Access time
    // statistics and eviction priorities are computed after all merges.
    auto curTs = entry.accessTimestamp;
    auto otherTs = blobInfo.meta.accessTimestamp;

    if (curTs.primaryTs() == otherTs.primaryTs()) {
      // The monitoring pipeline ignores zero-valued samples, so use a tiny epsilon to preserve the count of
      // in-sync blobs.
      gcAccessTimeGapSec.addSample(1e-6, tableTag);
    } else {
      auto gapSec = std::abs(int32_t(curTs.primaryTs()) - int32_t(otherTs.primaryTs()));
      gcAccessTimeGapSec.addSample(gapSec, tableTag);
    }

    entry.mergeAccessStats(otherTs, blobInfo.meta.accessCount);
  };
  const bool haveUndefinedBlobs =
      std::any_of(allBlobs.begin(), allBlobs.end(), [](const auto &entry) { return entry.isUndefinedTable; });

  uint32_t batchSize = config_.gc_list_batch_size();
  bool mergeSuccess = true;

  // Query each non-head serving target for access timestamps.
  for (size_t tIdx = 1; tIdx < servingTargets.size(); tIdx++) {
    auto targetId = servingTargets[tIdx];

    if (config_.skip_list_on_syncing_disk() && locator_.isTargetOnSyncingDisk(targetId)) {
      XLOGF(INFO,
            "GcChainProcessor: chain {} skipping merge from target {} (on disk with syncing chain)",
            chainId,
            targetId);
      continue;
    }

    for (const auto &table : tables_) {
      if (ctx_.isStopping()) {
        co_return false;
      }

      std::optional<kvcache::ListCursor> cursor;
      while (true) {
        if (ctx_.isStopping()) {
          co_return false;
        }

        auto listRpcGuard = gcListBlobsRpcRecorder.record();
        auto listResult = co_await kvCacheClient_.listBlobs(table, chainId, cursor, batchSize, {targetId});
        if (listResult.hasError()) {
          XLOGF(WARN,
                "GcChainProcessor: chain {} failed to list target {} table {}: {}",
                chainId,
                targetId,
                table,
                listResult.error());
          mergeSuccess = false;
          break;  // Skip this target for this table, continue with next.
        }
        listRpcGuard.succ();

        auto &blobList = listResult.value();
        for (const auto &blobInfo : blobList.blobs) {
          mergeBlob(table, blobInfo);
        }

        if (!blobList.nextCursor) {
          break;
        }
        cursor = std::move(blobList.nextCursor);

        co_await folly::coro::sleep(std::chrono::milliseconds(1));
      }
    }

    if (haveUndefinedBlobs) {
      std::optional<kvcache::ListCursor> cursor;
      do {
        if (ctx_.isStopping()) co_return false;
        auto listRpcGuard = gcListBlobsRpcRecorder.record();
        auto page = co_await kvCacheClient_.listUnknownTableBlobs(chainId, cursor, batchSize, targetId);
        if (!page) {
          XLOGF(WARN,
                "GcChainProcessor: chain {} failed to list undefined tables on target {}: {}",
                chainId,
                targetId,
                page.error());
          mergeSuccess = false;
          break;
        }
        listRpcGuard.succ();
        for (const auto &entry : page->blobs) mergeBlob(entry.tableName, entry.blob);
        cursor = std::move(page->nextCursor);
        if (cursor) co_await folly::coro::sleep(std::chrono::milliseconds(1));
      } while (cursor);
    }
  }

  co_return mergeSuccess;
}

// ---------------------------------------------------------------------------
// scanAndGcOnChain — run scanAndGC on every table for a given chain
// ---------------------------------------------------------------------------

CoTask<void> GcChainProcessor::scanAndGcOnChain(flat::ChainId chainId) {
  uint32_t batchSize = config_.gc_scan_batch_size();
  // Residual-GC chunk processing uses the same delete batch knob as eviction, so
  // the time-of-day window applies here as well.
  uint32_t processBatchSize = effectiveDeleteBatchSize(UtcClock::now());

  for (const auto &table : tables_) {
    if (ctx_.isStopping()) {
      co_return;
    }

    std::optional<kvcache::GcScanCursor> cursor;
    while (true) {
      if (ctx_.isStopping()) {
        co_return;
      }

      auto rpcGuard = gcScanAndGcRpcRecorder.record();
      auto result = co_await kvCacheClient_.scanAndGC(table, chainId, cursor, batchSize, processBatchSize);
      if (result.hasError()) {
        XLOGF(WARN, "GcChainProcessor: chain {} scanAndGC({}) failed: {}", chainId, table, result.error());
        break;  // Skip this table, continue with next.
      }
      rpcGuard.succ();

      auto &scanResult = result.value();
      auto tagSet = monitor::TagSet{{monitor::TagKey::kTag, table}};
      if (scanResult.processed > 0) {
        gcScanAndGcProcessed.addSample(scanResult.processed, tagSet);
      }
      if (scanResult.skipped > 0) {
        gcScanAndGcSkipped.addSample(scanResult.skipped, tagSet);
      }
      if (scanResult.failed > 0) {
        gcScanAndGcFailed.addSample(scanResult.failed, tagSet);
      }

      if (!scanResult.nextCursor) {
        break;  // No more GcChunks for this table.
      }
      cursor = std::move(scanResult.nextCursor);

      co_await folly::coro::sleep(std::chrono::milliseconds(1));
    }
  }

  // Discover residual GcChunks independently of MetaChunks: an interrupted EC
  // removal may have already removed the last blob of an undefined table.
  std::optional<kvcache::GcScanCursor> cursor;
  do {
    if (ctx_.isStopping() || !locator_.isGcOwnerLocal(chainId)) co_return;
    auto rpcGuard = gcScanAndGcRpcRecorder.record();
    auto result = co_await kvCacheClient_.scanAndGCUnknownTables(chainId, cursor, batchSize, processBatchSize);
    if (!result) {
      XLOGF(WARN, "GcChainProcessor: chain {} scanAndGCUnknownTables failed: {}", chainId, result.error());
      co_return;
    }
    rpcGuard.succ();
    // Longer than the 16-byte physical table-name limit, so it cannot collide with a table.
    const auto tagSet = monitor::TagSet{{monitor::TagKey::kTag, "<undefined_tables>"}};
    if (result->processed > 0) gcScanAndGcProcessed.addSample(result->processed, tagSet);
    if (result->skipped > 0) gcScanAndGcSkipped.addSample(result->skipped, tagSet);
    if (result->failed > 0) gcScanAndGcFailed.addSample(result->failed, tagSet);
    cursor = std::move(result->nextCursor);
    if (cursor) co_await folly::coro::sleep(std::chrono::milliseconds(1));
  } while (cursor);
}

}  // namespace hf3fs::gc_worker::server
