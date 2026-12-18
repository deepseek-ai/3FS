#include <folly/logging/xlog.h>
#include <optional>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// remove(span<KvBlobKey>) — batch force remove entry point
// ============================================================================

CoTask<std::vector<Result<KvRemoveRsp>>> KvCacheClient::remove(const std::string &table,
                                                               std::span<KvBlobKey> keys,
                                                               std::optional<uint64_t> timeout_us) {
  auto configResult = validateAndGetConfig(table);
  if (!configResult) {
    std::vector<Result<KvRemoveRsp>> results(keys.size(), makeError(configResult.error()));
    co_return results;
  }
  auto &config = **configResult;

  const auto &tableTagSet = config.ioTagCaches[static_cast<size_t>(KvApiType::kRemoveForce)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, tableTagSet);
  num_ops.addSample(1, tableTagSet);
  batch_size.addSample(keys.size(), tableTagSet);

  auto results = co_await startTransactions<KvBlobKey, KvRemoveRsp>(
      keys,
      [this, &table](KvExecutionContextWrapper &context, KvBlobKey &key) -> CoTask<Result<KvRemoveRsp>> {
        co_return co_await removeForceImpl(context, table, key);
      },
      [](const KvBlobKey &k) { return fmt::format("removeForce {}", k); },
      config,
      KvApiType::kRemoveForce,
      timeout_us);
  num_blobs.addSample(keys.size(), tableTagSet);
  for (size_t i = 0; i < results.size(); i++) {
    if (!results[i]) {
      num_failed_blobs.addSample(1, errorTagSet(tableTagSet, results[i].error().code()));
    }
  }
  co_return results;
}

// ============================================================================
// remove(span<KvBlobInfo>) — batch conditional remove entry point
// ============================================================================

CoTask<std::vector<Result<KvRemoveRsp>>> KvCacheClient::remove(const std::string &table,
                                                               std::span<KvBlobInfo> targets,
                                                               std::optional<uint64_t> timeout_us) {
  auto validTable = validateTableName(table);
  if (!validTable) {
    co_return std::vector<Result<KvRemoveRsp>>(targets.size(), makeError(validTable.error()));
  }
  if (!txnClient_) {
    co_return std::vector<Result<KvRemoveRsp>>(targets.size(), makeError(StorageClientCode::kNotInitialized));
  }
  // Classify the table and resolve maintenance defaults from one accepted snapshot.
  auto snapshot = getEffectiveConfig();
  if (!snapshot) {
    co_return std::vector<Result<KvRemoveRsp>>(targets.size(), makeError(StorageClientCode::kNotInitialized));
  }
  auto tableIt = snapshot->tables.find(table);
  const bool isUnknownTable = tableIt == snapshot->tables.end();
  std::optional<ResolvedTableConfig> fallbackConfig;
  if (isUnknownTable) {
    fallbackConfig.emplace(maintenanceConfig(*snapshot, table, KvApiType::kRemoveCond));
  }
  const auto &config = isUnknownTable ? *fallbackConfig : *tableIt->second;
  const auto &tags = config.ioTagCaches[static_cast<size_t>(KvApiType::kRemoveCond)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, tags);
  num_ops.addSample(1, tags);
  batch_size.addSample(targets.size(), tags);

  auto results = co_await startTransactions<KvBlobInfo, KvRemoveRsp>(
      targets,
      [this, &table, isUnknownTable](KvExecutionContextWrapper &context,
                                     KvBlobInfo &target) -> CoTask<Result<KvRemoveRsp>> {
        if (isUnknownTable) {
          if (!target.chainId || *target.chainId == flat::ChainId(0) || target.meta.etag.empty()) {
            co_return makeError(StorageClientCode::kInvalidArg,
                                "conditional removal of an unknown table requires an explicit chain and metadata etag");
          }
          if ((target.meta.storageType != StorageType::CR && target.meta.storageType != StorageType::EC) ||
              (target.meta.storageType == StorageType::CR && !target.meta.ec_groups.empty())) {
            co_return makeError(StorageClientCode::kInvalidArg,
                                "conditional removal has inconsistent storage metadata");
          }
          for (const auto &group : target.meta.ec_groups) {
            if (group.ecDataFragments == 0 || group.ecOffset >= group.totalFragments()) {
              co_return makeError(StorageClientCode::kInvalidArg, "conditional removal has an invalid EC group");
            }
          }
        }
        co_return co_await removeConditionalImpl(context, table, target);
      },
      [](const KvBlobInfo &target) { return fmt::format("removeCond {}", target.key); },
      config,
      KvApiType::kRemoveCond,
      timeout_us,
      !isUnknownTable /*resolveCrChains*/);
  num_blobs.addSample(targets.size(), tags);
  for (const auto &result : results) {
    if (!result) num_failed_blobs.addSample(1, errorTagSet(tags, result.error().code()));
  }
  co_return results;
}

// ============================================================================
// removeConditionalImpl — conditional delete (caller provides metadata)
// ============================================================================

CoTask<Result<KvRemoveRsp>> KvCacheClient::removeConditionalImpl(KvExecutionContextWrapper &context,
                                                                 const std::string &table,
                                                                 KvBlobInfo &target) {
  const auto &config = context.config;
  CO_RETURN_ON_ERROR(target.validate());

  auto physicalKey = makePhysicalKey(table, target.key.key);

  flat::ChainId crChainId;
  if (target.chainId) {
    crChainId = *target.chainId;
  } else {
    auto crChainResult = getCRChain(table, target.key, config, *context.crChains);
    CO_RETURN_ON_ERROR(crChainResult);
    crChainId = crChainResult->chainId;
  }
  auto blobId = blobKeyToChunkId(physicalKey);

  auto &meta = target.meta;

  // Record secondary access time age for observability.
  {
    auto secondaryTs = meta.accessTimestamp.secondaryTs();
    if (secondaryTs != 0) {
      auto now = UtcClock::now();
      auto ageUs = now.toMicroseconds() - static_cast<int64_t>(secondaryTs) * 1'000'000;
      if (ageUs >= 0) {
        auto age = Duration(std::chrono::microseconds(ageUs));
        remove_secondary_age.addSample(age, context.ioTagCache.opTagSet);

        auto threshold = kvConfig_.remove_log_recent_secondary_age();
        auto prob = meta.depth == 0 ? std::max(kvConfig_.remove_log_recent_secondary_prob(),
                                               kvConfig_.remove_log_recent_secondary_prob_root())
                                    : kvConfig_.remove_log_recent_secondary_prob();
        if (threshold.count() > 0 && age < threshold && folly::Random::randDouble01() < prob) {
          XLOGF(INFO,
                "removeCond key={} chainId={} size={} secondaryTs age={}",
                target.key,
                crChainId,
                meta.length,
                age);
        }
      }
    }
  }

  if (meta.storageType == StorageType::CR) {
    num_remove_cr.addSample(1, context.ioTagCache.opTagSet);
    // removeCR: atomic delete Meta + Data. A zero-length blob has no DataChunk, but removing a
    // non-existent chunk is a successful no-op in the storage engine, so the unconditional DataChunk
    // delete below is correct for both empty and non-empty blobs.
    std::vector<UpdateOp> updates;
    updates.reserve(2);
    updates.push_back(
        context.createRemoveUpdate(crChainId, blobId, KvMetaChunk, meta.etag, meta.accessTimestamp.raw()));
    updates.push_back(context.createRemoveUpdate(crChainId, blobId, KvDataChunk, ""));

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.removeCond_CR);

    // Meta operation is authoritative — if meta succeeds, data must also succeed (multiUpdate atomicity).
    if (!updates[0].status()) {
      XLOGF(WARN,
            "Conditional removeCR key={} chain={} meta remove failed: {}",
            target.key,
            crChainId,
            updates[0].status());
      if (updates[0].statusCode() == StorageClientCode::kChunkETagMismatch) {
        num_remove_stale.addSample(1, context.ioTagCache.opTagSet);
        co_return makeError(StorageClientCode::kStaleVersion, "conditional delete: version mismatch");
      }
      if (updates[0].statusCode() == StorageClientCode::kUpdateChunkNotFound) {
        co_return makeError(StorageClientCode::kChunkNotFound, "conditional delete: meta chunk already removed");
      }
      co_return makeError(updates[0].status());
    }
    XLOGF_IF(FATAL,
             !updates[1].status(),
             "Conditional removeCR key={} chain={} meta succeeded but data failed: {}",
             target.key,
             crChainId,
             updates[1].status());
    // No GcChunk cleanup for conditional delete (we don't know existingGc).
    co_return KvRemoveRsp{.removedMeta = std::move(meta), .gcInfo = std::nullopt};
  }

  // storageType == EC
  // removeEC: atomic delete Meta + create GcChunk. ec_groups non-empty → record explicit
  // removingGroups (ec_etag=""); implicit → record implicit etag (started=true).
  //
  // GcChunk uses FailIfExists (conditional delete never readCRs, so it cannot take over an existing
  // GcChunk). This is what makes conditional delete SAFE against an in-progress migration / cleanup
  // residual: it can never promote+clean a live writer's pendingGroup, so it cannot orphan-leak the
  // way force remove could (see removeForceImpl's grace guard). If ANY GcChunk coexists with the blob,
  // the FailIfExists conflicts and the atomic batch aborts — if meta.etag changed it reports
  // kStaleVersion; if the GcChunk already existed the batch returns kChunkAlreadyExists on the GcChunk
  // op, which we convert to kTxnPermanentError (not a transient retry — the caller must retry later or
  // use force remove).
  num_remove_ec.addSample(1, context.ioTagCache.opTagSet);
  KvCacheGcInfo gcInfo = KvCacheGcInfo::forCleanup(meta, std::nullopt);
  {
    std::vector<UpdateOp> updates;
    updates.reserve(2);
    updates.push_back(
        context.createRemoveUpdate(crChainId, blobId, KvMetaChunk, meta.etag, meta.accessTimestamp.raw()));
    auto gcOp =
        context
            .createInlineWrite(crChainId, blobId, KvGcChunk, gcInfo, UpdateFlags::FailIfExists, ETag(), gcInfo.gcEtag);
    CO_RETURN_ON_ERROR(gcOp);
    updates.push_back(std::move(*gcOp));

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.removeCond_EC);

    // Meta operation is authoritative — if meta succeeds, GcChunk must also succeed (multiUpdate atomicity).
    if (!updates[0].status()) {
      XLOGF(WARN,
            "Conditional removeEC key={} chain={} meta remove failed: {}",
            target.key,
            crChainId,
            updates[0].status());
      if (updates[0].statusCode() == StorageClientCode::kChunkETagMismatch) {
        num_remove_stale.addSample(1, context.ioTagCache.opTagSet);
        co_return makeError(StorageClientCode::kStaleVersion, "conditional delete: version mismatch");
      }
      if (updates[0].statusCode() == StorageClientCode::kUpdateChunkNotFound) {
        co_return makeError(StorageClientCode::kChunkNotFound, "conditional delete: meta chunk already removed");
      }
      // GcChunk FailIfExists conflict: a GcChunk (migration in progress / writeEC /
      // EC→CR overwrite residual) already coexists with this blob. Conditional delete
      // never does readCR, so it cannot safely take over (promote+merge) an existing
      // GcChunk. Fail permanently instead of returning kAbortedByBatch, which would
      // cause the transaction framework to retry indefinitely until GC clears the
      // residual. The caller should retry after GC settles, or use force remove.
      if (!updates[1].status() && updates[1].statusCode() == StorageClientCode::kChunkAlreadyExists) {
        co_return makeError(StorageClientCode::kTxnPermanentError,
                            "conditional delete: GcChunk already exists, retry later or use force remove");
      }
      co_return makeError(updates[0].status());
    }
    XLOGF_IF(FATAL,
             !updates[1].status(),
             "Conditional removeEC key={} chain={} meta succeeded but GcChunk failed: {}",
             target.key,
             crChainId,
             updates[1].status());
  }

  // Best-effort cleanup of EC fragments (implicit + explicit groups) + GcChunk.
  auto cleaned = co_await cleanupGcChunk(context, crChainId, blobId, gcInfo);
  if (!cleaned || !*cleaned) {
    XLOGF(WARN, "removeEC key={} chain={}: cleanup incomplete, keeping GcChunk for later GC", target.key, crChainId);
  }
  co_return KvRemoveRsp{.removedMeta = std::move(meta), .gcInfo = std::move(gcInfo)};
}

// ============================================================================
// removeForceImpl — force delete (read current state, then delete)
// ============================================================================

CoTask<Result<KvRemoveRsp>> KvCacheClient::removeForceImpl(KvExecutionContextWrapper &context,
                                                           const std::string &table,
                                                           KvBlobKey &key) {
  const auto &config = context.config;
  CO_RETURN_ON_ERROR(key.validate());

  auto physicalKey = makePhysicalKey(table, key.key);

  auto crChainResult = getCRChain(table, key, config, *context.crChains);
  CO_RETURN_ON_ERROR(crChainResult);
  auto crChainId = crChainResult->chainId;
  auto blobId = blobKeyToChunkId(physicalKey);

  // Read current state, dispatch based on status.
  auto crResult = co_await readCR(context, crChainId, blobId, key, kReadMeta | kReadGc);
  CO_RETURN_ON_ERROR(crResult);

  // MetaChunk not found — blob is not visible.
  if (!crResult->meta) {
    if (crResult->gcInfo) {
      auto &gc = *crResult->gcInfo;
      if (!gc.hasActiveWriterSuspect()) {
        // Cleanable GcChunk (implicit started and/or explicit removingGroups) — help clean up.
        XLOGF(DBG1, "Force remove key={} chain={}: already in deletion, helping cleanup", key, crChainId);
        IGNORE_RESULT(co_await cleanupGcChunk(context, crChainId, blobId, gc));  // best-effort
        co_return KvRemoveRsp{.removedMeta = std::nullopt, .gcInfo = gc};
      }
      // Active-writer suspect (implicit not started, or pendingGroups). If the GcChunk is older
      // than the takeover threshold the writer is likely dead — take over and clean up.
      // Force remove always uses the conservative preempt_inprogress_write_after, NOT the small
      // overwrite_in_progress_after: that small window is justified only for an in-place OVERWRITE
      // (it CAS-overwrites the old fragments, so winning the race leaves no garbage). Force remove
      // writes no new data, so it gets no such benefit — preempting any in-progress writer too early
      // is purely destructive and racy (out-of-place writer → orphan leak; in-place writer → it may
      // still commit afterwards and the blob reappears). So wait until the writer is almost surely dead.
      auto now = UtcClock::now();
      int64_t age = now.toMicroseconds() - gc.timestamp.toMicroseconds();
      auto threshold = config.preempt_inprogress_write_after;
      if (threshold.count() > 0 && age >= threshold.asUs().count()) {
        XLOGF(DBG1,
              "Force remove key={} chain={}: stale in-progress GcChunk (age={}us), taking over",
              key,
              crChainId,
              age);
        auto promoted = gc.promotedForCleanup();
        auto casOpResult =
            context
                .createInlineWrite(crChainId, blobId, KvGcChunk, promoted, UpdateFlags{}, gc.gcEtag, promoted.gcEtag);
        CO_RETURN_ON_ERROR(casOpResult);
        auto casOp = std::move(*casOpResult);
        co_await context.multiUpdate({&casOp, 1}, false, context.ioTagCache.removeForce_startGC);
        if (casOp.status()) {
          IGNORE_RESULT(co_await cleanupGcChunk(context, crChainId, blobId, promoted));  // best-effort
          co_return KvRemoveRsp{.removedMeta = std::nullopt, .gcInfo = promoted};
        }
        // CAS failure means someone else took over — fine, treat as success.
      }
    }

    // No GcChunk → blob doesn't exist.
    // GcChunk handled above (cleanable or stale taken over).
    // Active-writer suspect, recent → active writer, blob not visible → treat as not existing.
    // All cases: return OK (idempotent delete).
    num_remove_not_found.addSample(1, context.ioTagCache.opTagSet);
    co_return KvRemoveRsp{};
  }

  // MetaChunk exists — dispatch based on storage type.
  auto &meta = *crResult->meta;

  // A LIVE blob coexisting with an active-writer-suspect GcChunk means a foreign OUT-OF-PLACE write is
  // in progress on disjoint chains while the blob stays readable — only migration does this
  // (live Meta(implicit,E_old) + GcChunk{pendingGroups=[{G_new,E_new}]}). The EC removal
  // below would forCleanup, promoting that pendingGroup into removingGroups and
  // cleaning the (not-yet-fully-written) C_new fragments + dropping the GcChunk — but the migration
  // writer does not learn it was preempted until its commit CAS fails, so it keeps writing C_new
  // fragments afterward that nothing references → permanent orphan leak (GC only scans GcChunks).
  // Honor the same grace window writeImpl applies before preempting an out-of-place writer; after it
  // the writer is almost surely dead/aborted (or migration committed → blob is per-blob on retry) and
  // takeover is safe. Mirrors the !meta branch's preempt_inprogress_write_after gate.
  if (crResult->gcInfo && crResult->gcInfo->hasActiveWriterSuspect()) {
    auto now = UtcClock::now();
    int64_t age = now.toMicroseconds() - crResult->gcInfo->timestamp.toMicroseconds();
    auto threshold = config.preempt_inprogress_write_after;
    if (threshold.count() > 0 && age < threshold.asUs().count()) {
      num_remove_skipped_in_progress.addSample(1, context.ioTagCache.opTagSet);
      co_return makeError(StorageClientCode::kWriteConflict,
                          "in-progress out-of-place write (migration) too recent to force-remove");
    }
  }

  // Record secondary access time age for observability.
  {
    auto secondaryTs = meta.accessTimestamp.secondaryTs();
    if (secondaryTs != 0) {
      auto now = UtcClock::now();
      auto ageUs = now.toMicroseconds() - static_cast<int64_t>(secondaryTs) * 1'000'000;
      if (ageUs >= 0) {
        auto age = Duration(std::chrono::microseconds(ageUs));
        remove_secondary_age.addSample(age, context.ioTagCache.opTagSet);

        auto threshold = kvConfig_.remove_log_recent_secondary_age();
        auto prob = meta.depth == 0 ? std::max(kvConfig_.remove_log_recent_secondary_prob(),
                                               kvConfig_.remove_log_recent_secondary_prob_root())
                                    : kvConfig_.remove_log_recent_secondary_prob();
        if (threshold.count() > 0 && age < threshold && folly::Random::randDouble01() < prob) {
          XLOGF(INFO, "removeForce key={} chainId={} size={} secondaryTs age={}", key, crChainId, meta.length, age);
        }
      }
    }
  }

  // Compute maxAccessTimestamp for force remove access time protection.
  uint64_t forceRemoveMaxAccessTs = 0;
  if (config.force_remove_min_access_age.count() > 0) {
    auto now = UtcClock::now();
    auto cutoffSec = static_cast<uint32_t>(
        std::max<int64_t>(0, now.toSeconds() - config.force_remove_min_access_age.asSec().count()));
    forceRemoveMaxAccessTs = (static_cast<uint64_t>(cutoffSec) << 32) | cutoffSec;

    // Client-side early rejection: skip the multiUpdate round trip if the locally-read
    // access timestamp already exceeds the cutoff.
    auto primaryTs = meta.accessTimestamp.primaryTs();
    auto secondaryTs = meta.accessTimestamp.secondaryTs();
    if (primaryTs > cutoffSec || secondaryTs > cutoffSec) {
      num_remove_force_access_protected.addSample(1, context.ioTagCache.opTagSet);
      co_return MAKE_ERROR_F(StorageClientCode::kChunkAccessTimestampMismatch,
                             "force remove rejected: blob accessed too recently, key={}",
                             key);
    }
  }

  if (meta.storageType == StorageType::CR) {
    num_remove_cr.addSample(1, context.ioTagCache.opTagSet);
    // removeCR: atomic delete Meta + Data. A zero-length blob has no DataChunk, but removing a
    // non-existent chunk is a successful no-op in the storage engine, so the unconditional DataChunk
    // delete below is correct for both empty and non-empty blobs.
    std::vector<UpdateOp> updates;
    updates.reserve(2);
    updates.push_back(context.createRemoveUpdate(crChainId, blobId, KvMetaChunk, meta.etag, forceRemoveMaxAccessTs));
    updates.push_back(context.createRemoveUpdate(crChainId, blobId, KvDataChunk, ""));

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.removeForce_CR);

    if (updates[0].statusCode() == StorageClientCode::kUpdateChunkNotFound) {
      // Meta already removed by concurrent delete — blob is gone, no need to retry.
      co_return KvRemoveRsp{};
    }
    if (updates[0].statusCode() == StorageClientCode::kChunkAccessTimestampMismatch) {
      num_remove_force_access_protected.addSample(1, context.ioTagCache.opTagSet);
      co_return MAKE_ERROR_F(StorageClientCode::kChunkAccessTimestampMismatch,
                             "force remove rejected: blob accessed too recently, key={}",
                             key);
    }
    for (auto &update : updates) {
      if (!update.status()) {
        // CAS failed — force delete retries via transaction framework.
        co_return makeError(update.status());
      }
    }

    // Best-effort GcChunk cleanup (EC→CR transition residual: implicit and/or explicit groups).
    // The GcChunk must have no active writer suspect — cleanupGcChunk enforces this with DFATAL.
    // Unlike the EC path below, the CR path has no takeover (forCleanup with existingGc) logic, because
    // Meta(CR) + GcChunk(hasActiveWriterSuspect) should not coexist in normal operation. The
    // upstream guard at L364 would return kWriteConflict for recent active-writer GcChunks, but
    // when preempt_inprogress_write_after is zero (default) or age exceeds the threshold, the
    // guard falls through. Skip cleanup rather than DFATAL — GC will handle it eventually.
    if (crResult->gcInfo && !crResult->gcInfo->hasActiveWriterSuspect()) {
      IGNORE_RESULT(co_await cleanupGcChunk(context, crChainId, blobId, *crResult->gcInfo));  // best-effort
    }
    co_return KvRemoveRsp{.removedMeta = std::move(meta), .gcInfo = std::move(crResult->gcInfo)};
  }

  // storageType == EC
  // Meta(EC) + GcChunk same-chain coexistence is only diagnosed (logged) by readCR, never enforced;
  // the real safety net is the fragment-delete Meta-reference check.
  bool hadExistingGc = crResult->gcInfo.has_value();
  num_remove_ec.addSample(1, context.ioTagCache.opTagSet);

  // Build the GcChunk recording everything to clean: this meta's own EC location, plus any
  // residual (removingGroups / implicit slot) from a prior overwrite (merged in).
  KvCacheGcInfo gcInfo = KvCacheGcInfo::forCleanup(meta, crResult->gcInfo);
  {
    std::vector<UpdateOp> updates;
    updates.reserve(2);
    updates.push_back(context.createRemoveUpdate(crChainId, blobId, KvMetaChunk, meta.etag, forceRemoveMaxAccessTs));
    // GcChunk: CAS-update if one already exists (relaxed coexistence), else FailIfExists create.
    auto gcOp2 = context.createInlineWrite(crChainId,
                                           blobId,
                                           KvGcChunk,
                                           gcInfo,
                                           hadExistingGc ? UpdateFlags{} : UpdateFlags::FailIfExists,
                                           hadExistingGc ? crResult->gcInfo->gcEtag : ETag(),
                                           gcInfo.gcEtag);
    CO_RETURN_ON_ERROR(gcOp2);
    updates.push_back(std::move(*gcOp2));

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.removeForce_EC);

    if (updates[0].statusCode() == StorageClientCode::kUpdateChunkNotFound) {
      // Meta already removed by concurrent delete.
      if (!updates[1].status()) {
        // GcChunk write also failed — another remover handles cleanup.
        co_return KvRemoveRsp{};
      }
      // GcChunk was created/updated by us — fall through to best-effort cleanup below.
    } else if (updates[0].statusCode() == StorageClientCode::kChunkAccessTimestampMismatch) {
      num_remove_force_access_protected.addSample(1, context.ioTagCache.opTagSet);
      co_return MAKE_ERROR_F(StorageClientCode::kChunkAccessTimestampMismatch,
                             "force remove rejected: blob accessed too recently, key={}",
                             key);
    } else {
      for (auto &update : updates) {
        if (!update.status()) {
          // CAS/FailIfExists failed — force delete retries via transaction framework.
          co_return makeError(update.status());
        }
      }
    }
  }

  // Best-effort cleanup of EC fragments (implicit + explicit groups) + GcChunk.
  auto cleaned = co_await cleanupGcChunk(context, crChainId, blobId, gcInfo);
  if (!cleaned || !*cleaned) {
    XLOGF(WARN, "Force removeEC key={} chain={}: cleanup incomplete, keeping GcChunk for later GC", key, crChainId);
  }
  co_return KvRemoveRsp{.removedMeta = std::move(meta), .gcInfo = std::move(gcInfo)};
}

}  // namespace hf3fs::kvcache
