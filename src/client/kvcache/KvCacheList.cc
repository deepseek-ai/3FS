#include <algorithm>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/xlog.h>
#include <unordered_map>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// listBlobs — public list entry point
//
// Supports multi-target listing: when targetIds has multiple elements,
// lists from each target in parallel and merges results by key,
// taking max access timestamp per blob.
// ============================================================================

CoTryTask<KvBlobList> KvCacheClient::listBlobs(const std::string &table,
                                               flat::ChainId chainId,
                                               std::optional<ListCursor> cursor,
                                               uint32_t maxResults,
                                               std::vector<flat::TargetId> targetIds,
                                               std::optional<uint64_t> timeout_us) {
  auto configResult = validateAndGetConfig(table);
  CO_RETURN_ON_ERROR(configResult);
  auto &config = **configResult;

  const auto &ioTagCache = config.ioTagCaches[static_cast<size_t>(KvApiType::kListBlobs)];
  monitor::ScopedLatencyWriter overallLat(overall_latency, ioTagCache.opTagSet);
  num_ops.addSample(1, ioTagCache.opTagSet);

  // Shared request type and listing lambda
  struct ListReq {
    flat::ChainId chainId;
    std::optional<ListCursor> cursor;
    uint32_t maxResults;
    std::optional<flat::TargetId> targetId;
  };

  auto listOneTarget = [this, &table, &config, timeout_us](ListReq req) -> CoTask<Result<KvBlobList>> {
    auto results = co_await startTransactions<ListReq, KvBlobList>(
        std::span<ListReq>{&req, 1},
        [this, &table](KvExecutionContextWrapper &context, ListReq &r) -> CoTask<Result<KvBlobList>> {
          co_return co_await listBlobsImpl(context, table, r.chainId, r.cursor, r.maxResults, r.targetId);
        },
        [](const ListReq &r) { return fmt::format("list chain={}", r.chainId); },
        config,
        KvApiType::kListBlobs,
        timeout_us);
    co_return std::move(results[0]);
  };

  // --- Single target (0 or 1 targetIds) ---
  if (targetIds.size() <= 1) {
    auto targetId = targetIds.empty() ? std::nullopt : std::optional(targetIds[0]);
    auto r = co_await listOneTarget(ListReq{chainId, std::move(cursor), maxResults, targetId});
    CO_RETURN_ON_ERROR(r);
    co_return std::move(*r);
  }

  // --- Multi-target: parallel list + merge ---
  auto executor = co_await folly::coro::co_current_executor;
  std::vector<folly::coro::TaskWithExecutor<Result<KvBlobList>>> tasks;
  tasks.reserve(targetIds.size());

  for (auto tid : targetIds) {
    tasks.push_back(folly::coro::co_invoke([listOneTarget, chainId, cursor, maxResults, tid]() mutable
                                           -> CoTask<Result<KvBlobList>> {
                      co_return co_await listOneTarget(
                          ListReq{chainId, std::move(cursor), maxResults, std::optional(tid)});
                    }).scheduleOn(executor));
  }

  auto results = co_await folly::coro::collectAllRange(std::move(tasks));

  // Find the primary result: the target with the largest cursor scanned the
  // smallest range, so its blob list is the most conservative (all blobs are
  // above its cursor). Use it as the base. Targets without a cursor completed
  // the full scan — any can serve as primary if no target has a cursor.
  size_t primaryIdx = results.size();  // invalid sentinel
  std::optional<ListCursor> maxCursor;

  for (size_t ti = 0; ti < results.size(); ti++) {
    if (!results[ti]) {
      XLOGF(WARN,
            "listBlobs multi-target: target {} on chain {} failed: {}",
            targetIds[ti],
            chainId,
            results[ti].error());
      continue;
    }
    auto &blobList = *results[ti];
    if (blobList.nextCursor) {
      if (!maxCursor || blobList.nextCursor->chunkIdEnd > maxCursor->chunkIdEnd) {
        maxCursor = blobList.nextCursor;
        primaryIdx = ti;
      }
    } else if (primaryIdx == results.size()) {
      // No cursor (full scan completed) — use as fallback primary
      primaryIdx = ti;
    }
  }

  if (primaryIdx == results.size()) {
    co_return MAKE_ERROR_F(StorageClientCode::kServerError,
                           "listBlobs: all {} targets on chain {} failed",
                           targetIds.size(),
                           chainId);
  }

  // Build timestamp lookup from all non-primary targets.
  // key → (max primaryTs, max secondaryTs, max createTime)
  struct MergedTs {
    uint32_t primaryTs = 0;
    uint32_t secondaryTs = 0;
    UtcTime createTime;
  };
  std::unordered_map<std::string, MergedTs> tsMap;

  for (size_t ti = 0; ti < results.size(); ti++) {
    if (ti == primaryIdx || !results[ti]) continue;
    for (auto &blob : results[ti]->blobs) {
      auto &ts = tsMap[blob.key.key];
      ts.primaryTs = std::max(ts.primaryTs, blob.meta.accessTimestamp.primaryTs());
      ts.secondaryTs = std::max(ts.secondaryTs, blob.meta.accessTimestamp.secondaryTs());
      if (blob.meta.createTime > ts.createTime) {
        ts.createTime = blob.meta.createTime;
      }
    }
  }

  // Use primary's blob list as base, merge timestamps from other targets.
  KvBlobList merged;
  merged.nextCursor = maxCursor;  // largest cursor = most conservative
  auto &primaryBlobs = results[primaryIdx]->blobs;
  merged.blobs.reserve(primaryBlobs.size());

  for (auto &blob : primaryBlobs) {
    auto it = tsMap.find(blob.key.key);
    if (it != tsMap.end()) {
      auto &ts = it->second;
      auto mergedPrimary = std::max(blob.meta.accessTimestamp.primaryTs(), ts.primaryTs);
      auto mergedSecondary = std::max(blob.meta.accessTimestamp.secondaryTs(), ts.secondaryTs);
      blob.meta.accessTimestamp = AccessTimestamp((static_cast<uint64_t>(mergedPrimary) << 32) | mergedSecondary);
      if (ts.createTime > blob.meta.createTime) {
        blob.meta.createTime = ts.createTime;
      }
    }
    merged.blobs.push_back(std::move(blob));
  }

  co_return std::move(merged);
}

// ============================================================================
// listBlobsImpl — list MetaChunks on a chain
//
// The underlying listChunks scans [begin, end) from back to front (largest →
// smallest).  On first call (cursor == nullopt), we scan the full MetaChunk
// range [0x11, 0x12).  On subsequent calls, the cursor carries the exclusive
// upper bound from the previous page so we continue where we left off.
//
// Results are returned in natural descending order (largest key first).
// ============================================================================

CoTryTask<KvBlobList> KvCacheClient::listBlobsImpl(KvExecutionContextWrapper &context,
                                                   const std::string &table,
                                                   flat::ChainId chainId,
                                                   std::optional<ListCursor> cursor,
                                                   uint32_t maxResults,
                                                   std::optional<flat::TargetId> targetId) {
  // Build table-scoped scan range for MetaChunks.
  // MetaChunk ID = 0x11 + physicalKey = 0x11 + table + ':' + logicalKey
  // Scan range: [0x11 + table + ':', 0x11 + table + ';')
  // ';' is the character after ':', so this covers all keys with this table prefix.
  std::string beginStr;
  beginStr.push_back(static_cast<char>(KvMetaChunk));
  beginStr.append(table);
  beginStr.push_back(':');
  ChunkId metaBegin(beginStr);

  std::string endStr;
  endStr.push_back(static_cast<char>(KvMetaChunk));
  endStr.append(table);
  endStr.push_back(';');  // ':' + 1
  ChunkId metaEnd(endStr);

  // Validate cursor: chunkIdEnd must be within the table-scoped MetaChunk range.
  if (cursor) {
    if (cursor->chunkIdEnd <= metaBegin || cursor->chunkIdEnd > metaEnd) {
      co_return makeError(StorageClientCode::kInvalidArg, "cursor chunkIdEnd out of table MetaChunk range");
    }
  }

  ChunkId chunkIdEnd = cursor ? cursor->chunkIdEnd : metaEnd;

  auto op = context.createListChunksOp(chainId, metaBegin, chunkIdEnd, maxResults);
  op.preferredTargetId = targetId;
  co_await context.listChunks({&op, 1});

  if (!op.result.statusCode) {
    co_return makeError(op.result.statusCode.error());
  }

  KvBlobList blobList;
  blobList.blobs.reserve(op.result.chunkMetaVec.size());

  for (auto &chunkMeta : op.result.chunkMetaVec) {
    // Extract blobId from the MetaChunk's chunkId (replace 0x11 prefix with 0x10).
    auto blobId = getKvBlobId(chunkMeta.chunkId);

    KvCacheBlobMeta meta;
    auto deserResult = meta.deserializeFromChunkMeta(chainId, chunkMeta);
    if (!deserResult) {
      XLOGF(WARN,
            "listBlobs: failed to deserialize MetaChunk {}@{}: {}",
            chunkMeta.chunkId,
            chainId,
            deserResult.error());
      continue;  // Skip corrupted entries.
    }

    // Validate: blobId must have KvDataChunk prefix and key must not be empty.
    XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: blobId {} has invalid prefix", blobId);
    XLOGF_IF(FATAL, blobId.data().size() <= 1, "BUG: blobId {} has empty key", blobId);

    // Extract key from blobId (strip the 1-byte KvDataChunk prefix to get physical key,
    // then strip the table prefix to get logical key).
    auto physicalKey = blobId.data().substr(1);
    auto logicalKey = parsePhysicalKey(physicalKey, table);
    KvBlobKey key(std::move(logicalKey), meta.root, meta.depth);
    blobList.blobs.push_back(KvBlobInfo{std::move(key), std::move(meta), chainId});
  }

  // listChunks returns results from back to front (largest → smallest).
  // Return in natural descending order — no reverse.

  // Pagination: if more chunks exist, set cursor for the next call.
  // back() is the smallest blobId — use its MetaChunkId as the exclusive
  // upper bound for the next scan (listChunks scans downward from chunkIdEnd).
  if (op.result.moreChunksInRange && !blobList.blobs.empty()) {
    auto smallestPhysicalKey = makePhysicalKey(table, blobList.blobs.back().key.key);
    auto smallestBlobId = blobKeyToChunkId(smallestPhysicalKey);
    auto smallestMetaChunkId = getKvChunkId(smallestBlobId, KvMetaChunk);
    blobList.nextCursor = ListCursor{std::move(smallestMetaChunkId)};
  }

  co_return std::move(blobList);
}

}  // namespace hf3fs::kvcache
