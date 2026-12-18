#include <algorithm>
#include <folly/experimental/coro/Collect.h>
#include <limits>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/TableCatalog.h"
#include "common/utils/Int128.h"

namespace hf3fs::blob_kv {
namespace {

constexpr uint64_t kScanRpcTimeoutUs = 30'000'000;

Result<Deadline> nextDeadline(Deadline deadline, const std::atomic<bool> &stopRequested) {
  if (stopRequested.load(std::memory_order_relaxed)) {
    return makeError(StatusCode::kInterrupted, "Table scan stopped");
  }
  if (deadline.expired()) return makeError(deadlineExceeded("table scan"));
  const auto remaining = deadline.remaining();
  return Deadline::fromTimeout(remaining ? std::min(kScanRpcTimeoutUs, static_cast<uint64_t>(remaining->asUs().count()))
                                         : kScanRpcTimeoutUs);
}

void addStats(TableStats &out, const TableStats &part) {
  out.metaBytes += part.metaBytes;
  out.liveKeys += part.liveKeys;
  out.tombstones += part.tombstones;
  out.logicalBytes += part.logicalBytes;
  out.pendingRecords += part.pendingRecords;
  out.pendingBytes += part.pendingBytes;
  out.hddBlobs += part.hddBlobs;
  out.hddCapacityBytes += part.hddCapacityBytes;
  out.candidateRecords += part.candidateRecords;
  out.candidateBytes += part.candidateBytes;
  out.emptyValues += part.emptyValues;
  out.inlineKeys += part.inlineKeys;
  out.inlineBytes += part.inlineBytes;
}

// A sample read one SSD key chain in sampleEvery: multiply the SSD counts by (all key chains / key chains read).
void scaleSample(TableStats &stats, const TableStatsScan &progress) {
  const auto scale = [&](uint64_t &value, size_t chains) {
    const size_t sampled = (chains + progress.sampleEvery - 1) / progress.sampleEvery;
    value = static_cast<uint64_t>(static_cast<uint128_t>(value) * chains / sampled);
  };
  for (auto *value : {&stats.metaBytes,
                      &stats.liveKeys,
                      &stats.tombstones,
                      &stats.logicalBytes,
                      &stats.pendingRecords,
                      &stats.pendingBytes,
                      &stats.candidateRecords,
                      &stats.candidateBytes,
                      &stats.emptyValues,
                      &stats.inlineKeys,
                      &stats.inlineBytes}) {
    scale(*value, progress.keyChains);
  }
}

}  // namespace

CoTryTask<TableStats> Client::scanTableStats(Uuid table,
                                             const TableConfig &config,
                                             TableScanOptions options,
                                             const std::atomic<bool> &stopRequested) {
  if (options.pagesPerChain) co_return makeError(StatusCode::kInvalidArg, "Stats slices require scan progress");
  TableStatsScan progress;
  auto result = co_await scanTableStats(table, config, options, stopRequested, progress);
  CO_RETURN_ON_ERROR(result);
  if (!result->has_value()) co_return makeError(StatusCode::kFoundBug, "Incomplete full stats scan");
  co_return std::move(**result);
}

CoTryTask<std::optional<TableStats>> Client::scanTableStats(Uuid table,
                                                            const TableConfig &config,
                                                            TableScanOptions options,
                                                            const std::atomic<bool> &stopRequested,
                                                            TableStatsScan &progress) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(validateTableConfig(config));
  CO_RETURN_ON_ERROR(options.validate());
  const auto deadline = Deadline::fromTimeout(options.timeoutUs);
  const auto user = makeUserInfo();
  CO_RETURN_ON_ERROR(nextDeadline(deadline, stopRequested));

  using Kind = TableStatsScan::Kind;
  if (progress.ranges.empty()) {
    // Freeze the HDD chains of all chain table versions for this sweep, across all slices.
    const auto routing = chunkStore_->mgmtdClient().getRoutingInfo();
    auto chains = ChunkStore::allVersionChains(routing ? routing->raw().get() : nullptr, config.chunk_chain_table_id());
    CO_RETURN_ON_ERROR(chains);
    if (!progress.sampleEvery) co_return makeError(StatusCode::kInvalidArg, "Stats sample interval must be positive");
    progress.table = table;
    progress.startedAtUs = UtcTime::now().toMicroseconds();
    // Read SSD key chains 0, N, 2N, ... (N = sampleEvery; N = 1 reads all): keys are spread evenly over the fixed key
    // route by hash, so the chains read stand for the rest. HDD chains are always read in full: after the chain table
    // grows, older Blobs stay on the older versions' chains, so a fixed stride over all versions' chains is biased.
    // There are far fewer Blobs than keys.
    const auto &keyChains = keyStore_->chains();
    progress.keyChains = keyChains.size();
    for (size_t i = 0; i < keyChains.size(); i += progress.sampleEvery) {
      progress.ranges.push_back({.chain = keyChains[i], .kind = Kind::kMeta});
      progress.ranges.push_back({.chain = keyChains[i], .kind = Kind::kPending});
      progress.ranges.push_back({.chain = keyChains[i], .kind = Kind::kCandidate});
    }
    for (auto chain : *chains) progress.ranges.push_back({.chain = chain, .kind = Kind::kHdd});
  } else if (progress.table != table) {
    co_return makeError(StatusCode::kInvalidArg, "Stats progress belongs to another table");
  }

  std::atomic<bool> failed{false};
  const auto scanRange = [&](TableStatsScan::Range &range) -> CoTryTask<void> {
    for (uint32_t pages = 0; !options.pagesPerChain || pages < options.pagesPerChain; ++pages) {
      if (failed.load(std::memory_order_relaxed)) co_return Void{};
      auto rpcDeadline = nextDeadline(deadline, stopRequested);
      CO_RETURN_ON_ERROR(rpcDeadline);
      TableStats pageStats;
      auto end = range.cursor.end;
      bool more;
      if (range.kind == Kind::kHdd) {
        auto page = co_await chunkStore_->listTableBlobs(table, range.chain, end, options.pageSize, user, *rpcDeadline);
        CO_RETURN_ON_ERROR(page);
        pageStats.hddBlobs = page->chunkMetaVec.size();
        for (const auto &blob : page->chunkMetaVec) {
          if (blob.length > std::numeric_limits<uint64_t>::max() - pageStats.hddCapacityBytes) [[unlikely]] {
            co_return makeError(StatusCode::kDataCorruption, "HDD page capacity overflow");
          }
          pageStats.hddCapacityBytes += blob.length;
        }
        more = page->moreChunksInRange;
        if (more) end = page->chunkMetaVec.back().chunkId;
      } else {
        const bool pending = range.kind == Kind::kPending;
        const bool candidate = range.kind == Kind::kCandidate;
        auto bounds = metaChunkRangeForTable(table);
        if (pending) bounds = pendingChunkRangeForTable(table);
        if (candidate) bounds = maintenance::candidateChunkRangeForTable(table);
        const auto &[begin, tableEnd] = bounds;
        KeyStore::ListOp op{.chainId = range.chain,
                            .chunkIdBegin = begin,
                            .chunkIdEnd = end.value_or(tableEnd),
                            .maxResults = options.pageSize};
        CO_RETURN_ON_ERROR(co_await keyStore_->listChunks({&op, 1}, user, *rpcDeadline));
        if (!op.status) co_return makeError(std::move(op.status));
        const auto addKeyRecord = [&](const ChunkId &id, std::string_view value) -> Result<Void> {
          auto decoded = decodeKeyRecord(value, config);
          RETURN_ON_ERROR_MSG_WRAP(decoded, "MetaChunk {}", id);
          pageStats.metaBytes += value.size();
          if (decoded->record.tombstone) {
            ++pageStats.tombstones;
          } else {
            ++pageStats.liveKeys;
            pageStats.logicalBytes += decoded->logicalSize;
            if (!decoded->logicalSize) {
              ++pageStats.emptyValues;
            } else if (decoded->record.isInlineValue()) {
              ++pageStats.inlineKeys;
              pageStats.inlineBytes += decoded->logicalSize;
            }
          }
          return Void{};
        };
        std::vector<ChunkId> external;  // KeyRecords above the inline threshold are not listed with their values.
        for (const auto &meta : op.results) {
          if (pending) {
            ++pageStats.pendingRecords;
            pageStats.pendingBytes += meta.length;
          } else if (candidate) {
            ++pageStats.candidateRecords;
            pageStats.candidateBytes += meta.length;
          } else {
            CO_RETURN_ON_ERROR(parseListedMetaChunkKey(meta.chunkId));
            if (meta.inlineData.empty() || meta.inlineData.size() != meta.length) {
              external.push_back(meta.chunkId);
              continue;
            }
            CO_RETURN_ON_ERROR(addKeyRecord(meta.chunkId, meta.inlineData));
          }
        }
        if (!external.empty()) {
          auto reads = co_await keyStore_->batchRead(table, external, user, *rpcDeadline);
          CO_RETURN_ON_ERROR(reads);
          for (size_t i = 0; i < external.size(); ++i) {
            auto &read = (*reads)[i];
            if (!read.found) {
              // Removed after listing; the scan is an observation, not a snapshot.
              if (read.status.code() == StorageClientCode::kChunkNotFound) continue;
              co_return makeError(std::move(read.status));
            }
            CO_RETURN_ON_ERROR(
                addKeyRecord(external[i], {reinterpret_cast<const char *>(read.data.data()), read.data.size()}));
          }
        }
        more = op.moreChunksInRange;
        if (more) end = op.results.back().chunkId;
      }
      // A failed page contributes neither counts nor a cursor, so retry cannot
      // double-count its already decoded prefix.
      if (pageStats.hddCapacityBytes > std::numeric_limits<uint64_t>::max() - range.stats.hddCapacityBytes)
          [[unlikely]] {
        co_return makeError(StatusCode::kDataCorruption, "HDD range capacity overflow");
      }
      addStats(range.stats, pageStats);
      range.cursor.end = std::move(end);
      range.cursor.done = !more;
      recordMaintenanceProgress(table, "stats");
      if (!more) break;
    }
    co_return Void{};
  };

  const auto scan = [&](TableStatsScan::Range &range) -> CoTryTask<void> {
    auto result = co_await scanRange(range);
    if (!result) {
      recordMaintenanceIssue(table, "stats", result.error());
      range.cursor.retryLater();
      if (!options.pagesPerChain) failed.store(true, std::memory_order_relaxed);
    }
    CO_RETURN_ON_ERROR_MSG_WRAP(result, "{} chain {}", range.kind == Kind::kHdd ? "HDD" : "SSD", range.chain);
    co_return result;
  };
  std::vector<CoTryTask<void>> tasks;
  for (size_t index : selectScanChains(progress.ranges, options, &TableStatsScan::Range::cursor)) {
    tasks.push_back(scan(progress.ranges[index]));
  }
  auto parts = co_await folly::coro::collectAllWindowed(std::move(tasks), options.chainConcurrency);
  for (const auto &part : parts) {
    if (part) continue;
    if (!options.pagesPerChain) co_return makeError(part.error());
    XLOGF(WARN, "Stats scan slice failed: table={} error={}", table, part.error());
  }
  if (stopRequested.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
  if (!options.pagesPerChain) CO_RETURN_ON_ERROR(nextDeadline(deadline, stopRequested));
  if (!progress.complete()) co_return std::nullopt;
  TableStats stats;
  for (const auto &range : progress.ranges) {
    if (range.stats.hddCapacityBytes > std::numeric_limits<uint64_t>::max() - stats.hddCapacityBytes) [[unlikely]] {
      co_return makeError(StatusCode::kDataCorruption, "HDD capacity overflow");
    }
    addStats(stats, range.stats);
  }
  if (progress.sampleEvery > 1) scaleSample(stats, progress);
  if (!progress.completedAtUs) progress.completedAtUs = UtcTime::now().toMicroseconds();
  co_return stats;
}

}  // namespace hf3fs::blob_kv
