#include <algorithm>
#include <cassert>
#include <folly/logging/xlog.h>

#include "client/storage/StorageClient.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Result.h"
#include "common/utils/SemaphoreGuard.h"
#include "common/utils/StatusCode.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::storage::client::blob {

namespace {
// Combine the data-chunk list and meta-chunk list of one blob-id range into the blob-level chunk
// list. A blob is represented either by a plain data chunk (CR) or by a meta chunk (EC); both lists
// must come from the same snapshot so a blob is neither missed nor double-counted. Returns an error
// result if a meta chunk fails to deserialize.
ListChunksResult combineBlobLists(ChainId chainId,
                                  const ChunkIdRange &blobRange,
                                  const ListChunksOp &dataList,
                                  const ListChunksOp &metaList) {
  auto noMoreBlobAfter = [&](auto &list, auto blobId) -> bool {
    XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
    return !list.result.moreChunksInRange || blobId >= getBlobId(list.result.chunkMetaVec.back().chunkId);
  };

  std::map<ChunkId, ChunkMeta> blobs;
  bool moreChunksInRange = dataList.result.moreChunksInRange || metaList.result.moreChunksInRange;
  for (auto &chunk : dataList.result.chunkMetaVec) {
    auto blobId = chunk.chunkId;
    XLOGF_IF(FATAL, !isBlobId(blobId), "Not blobid");
    if (noMoreBlobAfter(metaList, blobId)) {
      blobs.emplace(blobId, chunk);
    } else {
      moreChunksInRange = true;
    }
  }

  for (auto &metaChunk : metaList.result.chunkMetaVec) {
    auto blobId = getBlobId(metaChunk.chunkId);
    if (noMoreBlobAfter(dataList, blobId)) {
      auto blobMeta = BlobMeta{};
      RETURN_ON_ERROR(blobMeta.deserialize(chainId, metaChunk));

      // create chunk meta from blob meta
      auto dataChunk = ChunkMeta{.chunkId = blobId,
                                 .updateVer = metaChunk.updateVer,
                                 .commitVer = metaChunk.commitVer,
                                 .chainVer = metaChunk.chainVer,
                                 .chunkState = ChunkState::CLEAN,
                                 .checksum = metaChunk.checksum,
                                 .length = blobMeta.length,
                                 .etag = metaChunk.etag,
                                 .timestamp = metaChunk.timestamp,
                                 .inlineData = {}};
      blobs.emplace(blobId, dataChunk);
    } else {
      moreChunksInRange = true;
    }
  }

  ChunkMetaVector chunkVec;
  for (auto iter = blobs.rbegin(); iter != blobs.rend(); iter++) {
    XLOGF_IF(FATAL,
             iter->second.chunkId < blobRange.begin || iter->second.chunkId >= blobRange.end,
             "BUG: {} {}",
             iter->second.chunkId,
             blobRange);
    XLOGF_IF(FATAL, !isBlobId(iter->second.chunkId), "Not blob id");
    if (chunkVec.size() < std::max(blobRange.maxNumChunkIdsToProcess, 1u)) {
      chunkVec.push_back(iter->second);
    } else {
      moreChunksInRange = true;
    }
  }

  if (chunkVec.empty()) {
    XLOGF_IF(FATAL, !dataList.result.chunkMetaVec.empty() || !metaList.result.chunkMetaVec.empty(), "BUG");
  }

  return ListChunksResult{Void{}, chunkVec, moreChunksInRange};
}
}  // namespace

CoTryTask<void> StorageClientBlobImpl::listChunks(std::span<ListChunksOp> ops,
                                                  const flat::UserInfo &userInfo,
                                                  const ReadOptions &options,
                                                  std::vector<ListChunksOp *> *failedOps) {
  size_t numTimestampOps = 0;
  for (auto &op : ops) {
    numTimestampOps += op.timestampRange.has_value();
  }

  // Timestamp-range and chunk-id-range listing take different paths with different semantics, so
  // one call must not mix them; reject the whole batch instead of silently splitting it.
  if (numTimestampOps > 0 && numTimestampOps < ops.size()) {
    XLOGF(ERR,
          "listChunks call mixes {} timestamp-range and {} chunk-id-range ops, not supported",
          numTimestampOps,
          ops.size() - numTimestampOps);
    std::vector<ListChunksOp *> ioPtrs = createVectorOfPtrsFromOps<ListChunksOp>(ops);
    for (auto op : ioPtrs) {
      setErrorCodeOfOp(op,
                       Status(StorageClientCode::kInvalidArg,
                              "cannot mix timestamp-range and chunk-id-range ops in one listChunks call"));
    }
    if (failedOps != nullptr) {
      collectFailedOps(ioPtrs, *failedOps, MethodType::listChunks, userInfo);
    }
    co_return Void{};
  }

  if (numTimestampOps > 0) {
    co_await listChunksByTimestamp(ops, userInfo, options, failedOps);
  } else {
    co_await listChunksBypassTxn(ops, userInfo, options, failedOps);
  }
  co_return Void{};
}

// Timestamp-range listing bypasses the transaction framework like the chunk-id-range path: the
// ops are forwarded directly to the storage client, which owns retry and sets nextTimestampRange
// from the last (pre-filter) chunk of each page. The blob layer then drops every non-DataChunk
// entry in place: the server's timestamp index covers all chunk types on the chain, but callers
// (the EC worker scan) want CR blobs only. A page may end up empty while moreChunksInRange is
// still set; callers continue via nextTimestampRange.
CoTryTask<void> StorageClientBlobImpl::listChunksByTimestamp(std::span<ListChunksOp> ops,
                                                             const flat::UserInfo &userInfo,
                                                             const ReadOptions &options,
                                                             std::vector<ListChunksOp *> *failedOps) {
  auto startTime = hf3fs::SteadyClock::now();
  auto requestTagSet = monitor::instanceTagSet(std::string{magic_enum::enum_name(MethodType::listChunks)});
  auto userTagSet = requestTagSet.newTagSet(monitor::TagKey::kUid, fmt::to_string(userInfo.uid));
  monitor::ScopedLatencyWriter overallLatency(overall_latency, requestTagSet);
  monitor::ScopedCounterWriter userCalls(
      concurrent_user_calls,
      atomic_concurrent_user_calls[static_cast<size_t>(MethodType::listChunks)].value,
      1,
      requestTagSet);
  num_running_ops.addSample(1, requestTagSet);
  SCOPE_EXIT { num_running_ops.addSample(-1, requestTagSet); };

  std::vector<ListChunksOp *> ioPtrs = createVectorOfPtrsFromOps<ListChunksOp>(ops);
  std::vector<ListChunksOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  co_await txnClient_->listChunks(ops, userInfo, options);

  ChunkTagSets chunkTagSets{requestTagSet};
  for (auto op : ioPtrs) {
    // Checks the pre-filter invariant (moreChunksInRange implies a non-empty page).
    checkAndRecordListResult(*op, chunkTagSets);
    if (!op->status()) {
      continue;
    }
    std::erase_if(op->result.chunkMetaVec,
                  [](const ChunkMeta &chunk) { return !chunk.chunkId.data().starts_with(ChunkType::DataChunk); });
  }

  addMetrics(ops, requestTagSet, userTagSet, startTime);
  collectFailedOps(ioPtrs, *failedOps, MethodType::listChunks, userInfo);
  reportNumFailedOps(*failedOps, MethodType::listChunks, userInfo);
  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::listChunksBypassTxn(std::span<ListChunksOp> ops,
                                                           const flat::UserInfo &userInfo,
                                                           const ReadOptions &options,
                                                           std::vector<ListChunksOp *> *failedOps) {
  auto startTime = hf3fs::SteadyClock::now();
  auto requestTagSet = monitor::instanceTagSet(std::string{magic_enum::enum_name(MethodType::listChunks)});
  auto userTagSet = requestTagSet.newTagSet(monitor::TagKey::kUid, fmt::to_string(userInfo.uid));
  monitor::ScopedLatencyWriter overallLatency(overall_latency, requestTagSet);
  monitor::ScopedCounterWriter userCalls(
      concurrent_user_calls,
      atomic_concurrent_user_calls[static_cast<size_t>(MethodType::listChunks)].value,
      1,
      requestTagSet);
  num_running_ops.addSample(1, requestTagSet);
  SCOPE_EXIT { num_running_ops.addSample(-1, requestTagSet); };

  std::vector<ListChunksOp *> ioPtrs = createVectorOfPtrsFromOps<ListChunksOp>(ops);
  std::vector<ListChunksOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  auto validOps = validateChunkIdRange(ioPtrs);

  if (!validOps.empty()) {
    // Build one MultiListChunksOp per blob-level op, each carrying the data-chunk range and the
    // meta-chunk range on the same chain, so both ranges are listed from a single snapshot.
    // Fault tolerance is handled entirely by batchMultiListChunks' storage-client-level retry
    // (including debug-flag fault injection), so there is no blob-layer injection here.
    //
    // The sub-ops are kept in one flat vector (2 per op: [data, meta]) to avoid a heap allocation
    // per op; each MultiListChunksOp then spans a 2-element window into it. The flat vector is
    // fully populated (and reserved so it never reallocates) before any span is taken, so the
    // spans stay valid for the whole call.
    std::vector<ListChunksOp> subOps;
    subOps.reserve(validOps.size() * 2);
    for (auto op : validOps) {
      subOps.push_back(txnClient_->createListChunksOp(op->chainId(),
                                                      op->chunkRange().begin,
                                                      op->chunkRange().end,
                                                      op->chunkRange().maxNumChunkIdsToProcess));
      auto metaRange = getChunkIdRange(op->chunkRange(), ChunkType::MetaChunk);
      subOps.push_back(txnClient_->createListChunksOp(op->chainId(),
                                                      metaRange.begin,
                                                      metaRange.end,
                                                      metaRange.maxNumChunkIdsToProcess));
    }

    std::vector<MultiListChunksOp> multiOps;
    multiOps.reserve(validOps.size());
    for (size_t i = 0; i < validOps.size(); i++) {
      multiOps.push_back(txnClient_->createMultiListChunksOp(std::span<ListChunksOp>(subOps).subspan(i * 2, 2)));
    }

    co_await txnClient_->batchMultiListChunks(multiOps, userInfo, options);

    ChunkTagSets chunkTagSets{requestTagSet};
    for (size_t i = 0; i < validOps.size(); i++) {
      auto op = validOps[i];
      auto &dataList = subOps[i * 2];
      auto &metaList = subOps[i * 2 + 1];
      if (!multiOps[i].status()) {
        setResultOfOp(op, makeError(multiOps[i].status()));
        continue;
      }
      // Same result invariants + metrics as the transaction path (see checkAndRecordListResult).
      checkAndRecordListResult(dataList, chunkTagSets);
      checkAndRecordListResult(metaList, chunkTagSets);
      setResultOfOp(op, combineBlobLists(op->chainId(), op->range, dataList, metaList));
    }
  } else {
    XLOGF_IF(ERR, ops.size() > 0, "Empty list of ops: all the {} listChunks ops are invalid", ops.size());
  }

  addMetrics(ops, requestTagSet, userTagSet, startTime);
  collectFailedOps(ioPtrs, *failedOps, MethodType::listChunks, userInfo);
  reportNumFailedOps(*failedOps, MethodType::listChunks, userInfo);
  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::queryLastChunk(std::span<QueryLastChunkOp> ops,
                                                      const flat::UserInfo &userInfo,
                                                      const ReadOptions &options,
                                                      std::vector<QueryLastChunkOp *> *failedOps) {
  ClientRequestContext requestCtx(MethodType::queryLastChunk, userInfo, &options.debug(), config_, ops.size());

  std::vector<QueryLastChunkOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  auto opsPtrs = createVectorOfPtrsFromOps<QueryLastChunkOp>(ops);
  std::vector<ListChunksOp> listOps;
  for (auto op : opsPtrs) {
    auto listOp = createListChunksOp(op->chainId(),
                                     op->chunkRange().begin,
                                     op->chunkRange().end,
                                     op->chunkRange().maxNumChunkIdsToProcess,
                                     op->userCtx);
    listOps.push_back(std::move(listOp));
  }

  // queryLastChunk (used for the file-length query) is read-only and lists chunk-id ranges (never
  // timestamp ranges), so it takes the same atomic batchMultiListChunks path as listChunks.
  co_await listChunksBypassTxn({listOps.begin(), listOps.end()}, userInfo, options, nullptr);

  for (size_t idx = 0; idx < listOps.size(); idx++) {
    auto &op = *opsPtrs[idx];
    auto &list = listOps[idx];
    if (!list.status()) {
      op.result = {list.status()};
      if (failedOps) {
        failedOps->push_back(&op);
      }
    } else if (list.chunkMetaVec()->empty()) {
      XLOGF_IF(FATAL, list.result.moreChunksInRange, "BUG");
      op.result = QueryLastChunkResult{Void{}, ChunkId(), 0, 0, 0, false};
    } else {
      op.result = QueryLastChunkResult{Void{},
                                       list.result.chunkMetaVec[0].chunkId,
                                       list.result.chunkMetaVec[0].length,
                                       0,
                                       0,
                                       list.result.moreChunksInRange};
      for (auto &chunk : list.result.chunkMetaVec) {
        op.result.totalNumChunks++;
        op.result.totalChunkLen += chunk.length;
      }
    }
  }

  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob