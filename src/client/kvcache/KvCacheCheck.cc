#include <atomic>
#include <fmt/format.h>
#include <folly/logging/xlog.h>
#include <map>
#include <type_traits>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fmt/core.h"

namespace hf3fs::kvcache {

using hf3fs::storage::client::isPermanentError;

namespace {

std::atomic<uint64_t> nextCheckId{0};

/// Run func(i) for each i in [0, count), collecting results into a vector.
/// When batchSize == 0: serial in the current coroutine (zero overhead).
/// When batchSize > 0: split into sub-batches, run via collectAllRange.
///
/// NOTE: std::vector<bool> is bit-packed; concurrent writes to different indices race.
/// We map bool -> uint8_t to give each element its own byte.
template <typename Func>
CoTask<std::vector<std::conditional_t<std::is_same_v<std::invoke_result_t<Func, size_t>, bool>,
                                      uint8_t,
                                      std::invoke_result_t<Func, size_t>>>>
runInBatches(size_t count, uint32_t batchSize, Func &&func) {
  using RawOutput = std::invoke_result_t<Func, size_t>;
  using Output = std::conditional_t<std::is_same_v<RawOutput, bool>, uint8_t, RawOutput>;
  std::vector<Output> outputs(count);

  if (count == 0) {
    co_return outputs;
  }
  if (batchSize == 0) {
    for (size_t i = 0; i < count; i++) {
      outputs[i] = func(i);
    }
    co_return outputs;
  }

  const folly::Executor::KeepAlive<> executor = co_await folly::coro::co_current_executor;

  auto numBatches = (count + batchSize - 1) / batchSize;
  std::vector<folly::coro::TaskWithExecutor<void>> tasks;
  tasks.reserve(numBatches);
  for (size_t b = 0; b < numBatches; b++) {
    auto start = b * batchSize;
    auto end = std::min(start + (size_t)batchSize, count);
    tasks.push_back(folly::coro::co_invoke([&outputs, &func, start, end]() -> CoTask<void> {
                      for (size_t i = start; i < end; i++) {
                        outputs[i] = func(i);
                      }
                      co_return;
                    }).scheduleOn(executor));
  }
  co_await folly::coro::collectAllRange(std::move(tasks));
  co_return outputs;
}

/// Deserialize a successful ReadIO into result. Returns true on success.
bool deserializeMetaInto(Result<std::optional<KvBlobReadRsp>> &result,
                         ReadIO &io,
                         flat::ChainId chainId,
                         const ChunkId &blobId) {
  KvCacheBlobMeta meta;
  auto deserResult = meta.deserialize(chainId, blobId, std::move(io.result));
  if (!deserResult) {
    result = makeError(deserResult.error());
    return false;
  }
  result = KvBlobReadRsp{std::move(meta), 0};
  return true;
}

}  // namespace

// ============================================================================
// Check fast-path helpers
// ============================================================================

void KvCacheClient::appendMetaReadIO(std::vector<ReadIO> &ios,
                                     flat::ChainId chainId,
                                     const ChunkId &blobId,
                                     uint32_t maxMetaSize,
                                     ReadFlags readFlags) {
  auto metaChunkId = getKvChunkId(blobId, KvMetaChunk);
  auto readIO = txnClient_->createReadIO(chainId, metaChunkId, 0, maxMetaSize, nullptr, nullptr);
  readIO.readFlags = readFlags;
  ios.push_back(std::move(readIO));
}

std::vector<ReadIO> KvCacheClient::buildPrimaryReadIOs(const CheckBatchContext &ctx,
                                                       const std::vector<size_t> &pendingIndices) {
  std::vector<ReadIO> readIOs;
  readIOs.reserve(pendingIndices.size());
  for (auto entryIdx : pendingIndices) {
    auto &entry = ctx.entries[entryIdx];
    appendMetaReadIO(readIOs, entry.chainId, entry.blobId, ctx.config.max_meta_chunk_size, ctx.metaReadFlags);
  }
  return readIOs;
}

CoTask<std::vector<size_t>> KvCacheClient::processPrimaryResults(
    const CheckBatchContext &ctx,
    const std::vector<size_t> &pendingIndices,
    std::vector<ReadIO> &readIOs,
    std::vector<Result<std::optional<KvBlobReadRsp>>> &results,
    bool skipResolved) {
  auto batchSize = kvConfig_.check_fast_path_deser_batch_size();

  // Returns true if the entry needs outer retry (transient error).
  // Thread safety: each entry has a unique reqIdx, so concurrent batches never write the same results[] slot.
  auto shouldRetry = co_await runInBatches(pendingIndices.size(), batchSize, [&](size_t pi) -> bool {
    auto &entry = ctx.entries[pendingIndices[pi]];

    if (skipResolved) {
      auto &r = results[entry.reqIdx];
      if (r || isPermanentError(r.error().code())) {
        return false;
      }
    }

    auto &primaryIO = readIOs[pi];
    // Check the status code before materializing a Status: OpBase::status() deep-copies the error
    // Status (heap-allocated rep + message), which is hot since cache misses are errors.
    auto statusCode = primaryIO.statusCode();

    if (statusCode == StatusCode::kOK) {
      if (!deserializeMetaInto(results[entry.reqIdx], primaryIO, entry.chainId, entry.blobId)) {
        return true;
      }
      // During rollback, report per-blob EC data as missing.
      auto &r = results[entry.reqIdx];
      if (ctx.config.per_blob_ec_rollback && r && r->has_value() && (*r)->meta.isPerBlobEc()) {
        r = std::optional<KvBlobReadRsp>(std::nullopt);
      }
      return false;
    }
    if (statusCode == StorageClientCode::kChunkNotFound) {
      results[entry.reqIdx] = std::optional<KvBlobReadRsp>(std::nullopt);
      return false;
    }
    // Copy the full Status only when it must be stored in the result.
    results[entry.reqIdx] = makeError(primaryIO.status());
    return !isPermanentError(statusCode);
  });

  std::vector<size_t> retryIndices;
  for (size_t i = 0; i < shouldRetry.size(); i++) {
    if (shouldRetry[i]) {
      retryIndices.push_back(pendingIndices[i]);
    }
  }
  co_return retryIndices;
}

std::optional<CheckEntry> KvCacheClient::resolveCheckEntry(size_t reqIdx,
                                                           KvBlobReadReq &req,
                                                           const std::string &table,
                                                           const ResolvedTableConfig &config,
                                                           const std::vector<flat::ChainId> &crChains,
                                                           std::vector<Result<std::optional<KvBlobReadRsp>>> &results) {
  auto validateResult = req.validate();
  if (!validateResult) {
    results[reqIdx] = makeError(validateResult.error());
    return std::nullopt;
  }

  auto physicalKey = makePhysicalKey(table, req.key.key);
  auto crChainResult = getCRChain(table, req.key, config, crChains);
  if (!crChainResult) {
    results[reqIdx] = makeError(crChainResult.error());
    return std::nullopt;
  }

  CheckEntry entry;
  entry.reqIdx = reqIdx;
  entry.chainId = crChainResult->chainId;
  entry.blobId = blobKeyToChunkId(physicalKey);
  XLOGF_IF(FATAL, !isKvBlobId(entry.blobId), "BUG: blobId has invalid prefix, key={}", req.key);

  return entry;
}

// ============================================================================
// checkFastPath — fast-path check bypassing transaction framework
// ============================================================================

CoTask<std::vector<Result<std::optional<KvBlobReadRsp>>>> KvCacheClient::checkFastPath(
    const std::string &table,
    std::span<KvBlobReadReq> reqs,
    std::optional<uint64_t> timeout_us,
    bool skipUpdateAccessTs) {
  auto configResult = validateAndGetConfig(table);
  if (!configResult) {
    std::vector<Result<std::optional<KvBlobReadRsp>>> results(reqs.size(), makeError(configResult.error()));
    co_return results;
  }
  auto &config = **configResult;

  // Resolve CR chains once at entry point — avoids repeated getCurrentRoutingInfo() calls.
  auto routing = txnClient_->getCurrentRoutingInfo();
  auto chainTable = routing->raw()->getChainTable(config.cr_chain_table_id, config.cr_chain_table_version);
  if (!chainTable) {
    std::vector<Result<std::optional<KvBlobReadRsp>>> results(
        reqs.size(),
        MAKE_ERROR_F(StorageClientCode::kRoutingError,
                     "CR chain table not found, tableId={} version={}",
                     config.cr_chain_table_id,
                     config.cr_chain_table_version));
    co_return results;
  }
  const auto &crChains = chainTable->chains;

  const auto &tableTagSet = config.ioTagCaches[static_cast<size_t>(KvApiType::kCheck)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, tableTagSet);
  num_ops.addSample(1, tableTagSet);
  batch_size.addSample(reqs.size(), tableTagSet);

  auto metaReadFlags = ReadFlags{};
  if (!skipUpdateAccessTs) {
    metaReadFlags = ReadFlags::UPDATE_ACCESS_TS_SECONDARY;
  }
  auto userInfo = effectiveUserInfo(config);

  // --- Phase 1: Resolve chains and create entries ---
  std::vector<Result<std::optional<KvBlobReadRsp>>> results(reqs.size(), makeError(StorageClientCode::kNotInitialized));
  std::vector<CheckEntry> entries;
  entries.reserve(reqs.size());

  auto resolveResults = co_await runInBatches(reqs.size(),
                                              kvConfig_.check_fast_path_resolve_batch_size(),
                                              [&](size_t i) -> std::optional<CheckEntry> {
                                                return resolveCheckEntry(i, reqs[i], table, config, crChains, results);
                                              });
  for (auto &r : resolveResults) {
    if (r) entries.push_back(std::move(*r));
  }

  if (entries.empty()) {
    co_return results;
  }

  // --- Phase 2: Outer retry loop ---
  auto readOptions = buildCheckReadOptions(config.enable_checksum_on_read, timeout_us);
  bool updateAllReplicas = !skipUpdateAccessTs && config.check_update_all_replicas_access_ts;
  auto checkId = nextCheckId.fetch_add(1, std::memory_order_relaxed);
  CheckBatchContext ctx{config, entries, userInfo, readOptions, metaReadFlags, updateAllReplicas, checkId};

  std::vector<size_t> pendingIndices;
  pendingIndices.reserve(entries.size());
  for (size_t i = 0; i < entries.size(); i++) {
    pendingIndices.push_back(i);
  }

  auto backoffRetry = buildCheckOuterRetry(timeout_us);

  while (!pendingIndices.empty()) {
    auto waitBudget = backoffRetry.getWaitTime();
    if (waitBudget.count() == 0) {
      break;  // Timed out
    }

    pendingIndices = co_await checkBatchRead(ctx, pendingIndices, results);

    if (!pendingIndices.empty()) {
      num_txn_retries.addSample(pendingIndices.size(), tableTagSet);
      co_await folly::coro::sleep(waitBudget);
    }
  }

  // Remaining pending entries -> timeout (preserve last transient error if any)
  if (!pendingIndices.empty()) {
    for (auto idx : pendingIndices) {
      auto &r = results[entries[idx].reqIdx];
      XLOGF_IF(DFATAL, r, "already successed but still in pending indices");
      if (!r && r.error().code() == StorageClientCode::kNotInitialized) {
        r = makeError(StorageClientCode::kTimeout, "check retry exhausted");
      }
    }
  }

  // --- Phase 3: Metrics ---
  num_blobs.addSample(reqs.size(), tableTagSet);
  int64_t notFoundCount = 0;
  std::map<status_code_t, int64_t> errorCounts;
  for (auto &r : results) {
    if (!r) {
      errorCounts[r.error().code()]++;
    } else if (!r->has_value()) {
      notFoundCount++;
    }
  }
  for (auto &[code, cnt] : errorCounts) {
    num_failed_blobs.addSample(cnt, errorTagSet(tableTagSet, code));
  }
  if (notFoundCount > 0) {
    num_blob_not_found.addSample(notFoundCount, tableTagSet);
  }
  if (!errorCounts.empty()) {
    std::vector<std::string> frags;
    frags.reserve(errorCounts.size());
    for (auto &[code, cnt] : errorCounts) {
      frags.push_back(fmt::format("{}({})={}", StatusCode::toString(code), code, cnt));
    }
    XLOGF(WARN,
          "checkFastPath: errors after retries, checkId={}, table={}, batchSize={}, errors=[{}], pendingIndices={}, "
          "userTimeout={}us, outerRetry=[{}], elapsed={}ms",
          checkId,
          table,
          reqs.size(),
          fmt::join(frags, ", "),
          pendingIndices.size(),
          timeout_us.has_value() ? fmt::format("{}", *timeout_us) : "none",
          backoffRetry.describe(),
          backoffRetry.getElapsedTime().count());
  }
  co_return results;
}

// ============================================================================
// checkBatchRead — single batchRead round
// ============================================================================

CoTask<std::vector<size_t>> KvCacheClient::checkBatchRead(const CheckBatchContext &ctx,
                                                          const std::vector<size_t> &pendingIndices,
                                                          std::vector<Result<std::optional<KvBlobReadRsp>>> &results) {
  auto readIOs = buildPrimaryReadIOs(ctx, pendingIndices);
  if (readIOs.empty()) {
    co_return std::vector<size_t>{};
  }

  if (!ctx.updateAllReplicasAccessTs) {
    auto callerInfo = fmt::format("check#{}:default", ctx.checkId);
    for (auto &io : readIOs) {
      io.callerInfo = callerInfo;
    }
    co_await txnClient_->batchRead(readIOs, ctx.userInfo, ctx.readOptions);
    co_return co_await processPrimaryResults(ctx, pendingIndices, readIOs, results);
  }

  // Dual-target mode: send batchRead to both head and tail to update timestamps on all replicas.
  auto tailReadIOs = buildPrimaryReadIOs(ctx, pendingIndices);

  auto headCallerInfo = fmt::format("check#{}:head", ctx.checkId);
  auto tailCallerInfo = fmt::format("check#{}:tail", ctx.checkId);
  for (auto &io : readIOs) {
    io.callerInfo = headCallerInfo;
  }
  for (auto &io : tailReadIOs) {
    io.callerInfo = tailCallerInfo;
  }

  auto headOptions = ctx.readOptions;
  headOptions.targetSelection().set_mode(storage::client::TargetSelectionMode::PreferHead);
  auto tailOptions = ctx.readOptions;
  tailOptions.targetSelection().set_mode(storage::client::TargetSelectionMode::PreferTail);

  co_await folly::coro::collectAll(txnClient_->batchRead(readIOs, ctx.userInfo, headOptions),
                                   txnClient_->batchRead(tailReadIOs, ctx.userInfo, tailOptions));

  // Process head results; entries with transient errors get a second chance from tail.
  auto headRetryIndices = co_await processPrimaryResults(ctx, pendingIndices, readIOs, results);
  if (headRetryIndices.empty()) {
    co_return headRetryIndices;
  }
  co_return co_await processPrimaryResults(ctx, pendingIndices, tailReadIOs, results, /*skipResolved=*/true);
}

}  // namespace hf3fs::kvcache
