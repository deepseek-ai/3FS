#include <algorithm>
#include <folly/container/Enumerate.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "client/storage/ClientRequestContext.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

CoTask<RemoveChunksResult> StorageClientBlobImpl::removeChunksImpl(ExecutionContextWrapper &context,
                                                                   const RemoveChunksOp &remove) {
  if (!inBlobIdRange(remove.chunkRange())) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }

  // Chunks to remove, either listed from the range or point-read by exact id; the removal logic
  // below is shared by both.
  ChunkMetaVector dataChunks;
  ChunkMetaVector metaChunks;
  bool moreChunksInRange = false;

  if (remove.chunkRange().end == remove.chunkRange().begin.rangeEndForCurrentChunk()) {
    // [id, id.rangeEndForCurrentChunk()) removes exactly id. With byte-inverted metadata
    // keys, a descending scan from this upper bound can skip id. Probe the DataChunk
    // with a zero-length read and fetch the inline MetaChunk by exact id. One multiRead
    // keeps CR/EC classification in a single server-side request.
    const auto blobId = remove.chunkRange().begin;
    std::vector<ReadIO> reads;
    reads.reserve(2);
    reads.push_back(context.createReadIO(remove.chainId(), blobId, ChunkType::DataChunk, 0, 0, nullptr, nullptr));
    reads.push_back(context.createReadIO(remove.chainId(), blobId, ChunkType::MetaChunk, 0, 4096, nullptr, nullptr));
    co_await context.multiRead({reads.begin(), reads.end()});
    for (auto &read : reads) {
      auto status = read.status();
      if (!status && status.code() != StorageClientCode::kChunkNotFound) {
        co_return makeError(status);
      }
    }
    if (reads[0].result.lengthInfo) {
      // The CR removal below only needs the blob id.
      dataChunks.emplace_back().chunkId = blobId;
    }
    if (reads[1].result.lengthInfo) {
      const auto &ioresult = reads[1].result;
      // The read must cover the whole inline payload or the BlobMeta deserialization below would
      // see a truncated buffer.  MetaChunks are written with chunkSize 4096 (createInlineWrite),
      // matching the read window above, so a shorter read means a malformed chunk.
      if (*ioresult.lengthInfo < ioresult.chunkTotalLen) {
        XLOGF(DFATAL,
              "Blob {}@{} meta chunk read truncated: read {} of {} bytes",
              blobId,
              remove.chainId(),
              *ioresult.lengthInfo,
              ioresult.chunkTotalLen);
        co_return makeError(StorageClientCode::kFoundBug, "blob meta chunk larger than the read window");
      }
      // Rebuild the ChunkMeta a list of the meta range would have returned.
      auto &meta = metaChunks.emplace_back();
      meta.chunkId = getChunkId(blobId, ChunkType::MetaChunk);
      meta.updateVer = ioresult.updateVer;
      meta.commitVer = ioresult.commitVer;
      meta.chainVer = ioresult.commitChainVer;
      meta.length = ioresult.chunkTotalLen;
      meta.etag = ioresult.etag;
      meta.inlineData.assign(ioresult.allocatedBuf.data.begin(), ioresult.allocatedBuf.data.end());
    }
  } else {
    std::vector<ListChunksOp> lists;
    lists.push_back(txnClient_->createListChunksOp(remove.chainId(),
                                                   remove.chunkRange().begin,
                                                   remove.chunkRange().end,
                                                   remove.chunkRange().maxNumChunkIdsToProcess));
    auto metaRange = getChunkIdRange(remove.chunkRange(), ChunkType::MetaChunk);
    lists.push_back(txnClient_->createListChunksOp(remove.chainId(),
                                                   metaRange.begin,
                                                   metaRange.end,
                                                   metaRange.maxNumChunkIdsToProcess));
    // Both ranges are wrapped in one MultiListChunksOp so they come from a single server-side
    // snapshot and a blob mid CR<->EC transition is classified exactly once; a torn read would
    // only be caught later by the update-time conflict checks and cost a useless retry.
    std::vector<MultiListChunksOp> multiLists;
    multiLists.push_back(txnClient_->createMultiListChunksOp(std::span<ListChunksOp>(lists)));
    co_await context.batchMultiListChunks({multiLists.begin(), multiLists.end()});
    if (!multiLists[0].status()) {
      co_return makeError(multiLists[0].status());
    }
    for (auto &list : lists) {
      if (!list.status()) {
        co_return makeError(list.status());
      }
    }
    dataChunks = std::move(lists[0].result.chunkMetaVec);
    metaChunks = std::move(lists[1].result.chunkMetaVec);
    moreChunksInRange = lists[0].result.moreChunksInRange || lists[1].result.moreChunksInRange;
  }

  // No DataChunk and no MetaChunk in the range: nothing to remove (the chain holds
  // no live blobs in this range).
  if (dataChunks.empty() && metaChunks.empty()) {
    num_empty_removes.addSample(1, context.requestTagSet);
  }

  const auto maxChunks = remove.chunkRange().maxNumChunkIdsToProcess;
  // Number of blobs coalesced into one multiUpdate.  With batchSize == 1 each window
  // holds a single blob, so the per-blob handling below is identical to the legacy,
  // one-blob-per-RPC behavior; larger values just fold more blobs into the same RPC.
  const size_t batchSize = std::max<size_t>(1, config_.remove_batch_size());

  // Plain data (CR) chunks: coalesce the per-blob [remove DataChunk, check MetaChunk
  // not exists] pairs into a single multiUpdate per window.
  {
    auto &chunks = dataChunks;
    for (size_t base = 0; base < chunks.size(); base += batchSize) {
      size_t count = std::min(batchSize, chunks.size() - base);
      std::vector<UpdateOp> updates;
      updates.reserve(count * 2);
      for (size_t i = base; i < base + count; ++i) {
        updates.push_back(context.createRemoveUpdate(remove.chainId(), chunks[i].chunkId, ChunkType::DataChunk, ""));
        updates.push_back(context.createCheckNotExists(remove.chainId(), chunks[i].chunkId, ChunkType::MetaChunk));
      }
      co_await context.multiUpdate({updates.begin(), updates.end()});

      // multiUpdate is atomic: the whole batch commits or aborts together, so the
      // batch must be judged as a whole rather than blob by blob.  Whichever op
      // tripped the abort carries the real status; its siblings only show
      // kAbortedByBatch, so we scan every op for the conflict signals first.  A
      // concurrent writer can drop the DataChunk (kUpdateChunkNotFound) or
      // resurrect the MetaChunk (kChunkAlreadyExists); either means back off and
      // retry the whole range.
      for (auto &update : updates) {
        auto code = update.statusCode();
        if (code == StorageClientCode::kUpdateChunkNotFound || code == StorageClientCode::kChunkAlreadyExists) {
          num_remove_conflict_retry.addSample(1, context.requestTagSet);
          co_return makeError(StorageClientCode::kTxnWaitAndRetry);
        }
      }
      auto result = checkUpdateResults(updates);
      if (!result) {
        if (context.removedBlobs >= maxChunks) {
          co_return RemoveChunksResult(Void{}, context.removedBlobs, true);
        }
        CO_RETURN_ERROR(result);
      }
      context.removedBlobs += count;
      num_removed_cr_blobs.addSample(count, context.requestTagSet);
    }
  }

  // EC blobs: coalesce the per-blob [remove MetaChunk, write GcChunk] pairs into a
  // single multiUpdate per window, then clean up the EC fragments concurrently.
  {
    auto &chunks = metaChunks;
    for (size_t base = 0; base < chunks.size(); base += batchSize) {
      size_t count = std::min(batchSize, chunks.size() - base);
      std::vector<UpdateOp> updates;
      std::vector<ChunkId> blobIds;
      std::vector<GcInfo> gcInfos;
      updates.reserve(count * 2);
      blobIds.reserve(count);
      gcInfos.reserve(count);
      for (size_t i = base; i < base + count; ++i) {
        auto blobId = getBlobId(chunks[i].chunkId);
        auto blobMeta = BlobMeta{};
        CO_RETURN_ON_ERROR(blobMeta.deserialize(remove.chainId(), chunks[i]));
        blobIds.push_back(blobId);
        gcInfos.push_back(GcInfo(blobMeta, true));
        auto &gcInfo = gcInfos.back();
        // remove meta
        updates.push_back(context.createRemoveUpdate(remove.chainId(), blobId, ChunkType::MetaChunk, blobMeta.etag));
        // write GC
        updates.push_back(context.createInlineWrite(remove.chainId(),
                                                    blobId,
                                                    ChunkType::GcChunk,
                                                    gcInfo,
                                                    UpdateFlags::FailIfExists,
                                                    "",
                                                    gcInfo.gcEtag));
      }
      co_await context.multiUpdate({updates.begin(), updates.end()});

      // multiUpdate is atomic: the whole batch commits or aborts together, so it
      // is checked as a whole.  Scan every op for the conflict signals first
      // (the aborting op carries the real status, its siblings only show
      // kAbortedByBatch): a concurrent writer can drop the MetaChunk
      // (kUpdateChunkNotFound) or leave a stale GcChunk (kChunkAlreadyExists),
      // both of which mean back off and retry the whole range.
      for (auto &update : updates) {
        auto code = update.statusCode();
        if (code == StorageClientCode::kUpdateChunkNotFound || code == StorageClientCode::kChunkAlreadyExists) {
          num_remove_conflict_retry.addSample(1, context.requestTagSet);
          co_return makeError(StorageClientCode::kTxnWaitAndRetry);
        }
      }
      auto result = checkUpdateResults(updates);
      if (!result) {
        if (context.removedBlobs >= maxChunks) {
          co_return RemoveChunksResult(Void{}, context.removedBlobs, true);
        }
        CO_RETURN_ERROR(result);
      }
      context.removedBlobs += count;
      num_removed_ec_blobs.addSample(count, context.requestTagSet);

      // Fragment + GcChunk cleanup is best-effort (leftovers are reclaimed later by
      // the GC scanner) and batched by chain across the whole window.
      co_await removeECBlobsBatched(context, remove.chainId(), {blobIds.begin(), blobIds.end()}, gcInfos);
    }
  }

  co_return RemoveChunksResult(Void{}, context.removedBlobs, moreChunksInRange);
}

namespace {

struct RemoveOpTask {
  size_t tag;  // opaque caller id, echoed back in onResult
  flat::ChainId chain;
  ChunkId blobId;
  ChunkType chunkType;
  ETag etag;
};

// Remove chunks, coalesced into one atomic multiUpdate per chain to save RPC round
// trips.  Because the per-chain multiUpdate is atomic, one op failing (not found /
// etag mismatch / error) aborts its whole chain and tags the innocent siblings
// kAbortedByBatch.  Those victims are retried individually (batchUpdate runs
// independent single-op updates) so one bad blob can't block the rest of the window.
// `onResult` is invoked once per task with its definitive status.
CoTask<void> removeByChainWithRetry(ExecutionContextWrapper &context,
                                    std::vector<RemoveOpTask> tasks,
                                    const std::function<void(const RemoveOpTask &, const Status &)> &onResult) {
  if (tasks.empty()) {
    co_return;
  }

  std::map<flat::ChainId, std::vector<UpdateOp>> chainOps;
  std::map<flat::ChainId, std::vector<RemoveOpTask>> chainTasks;
  for (auto &task : tasks) {
    chainOps[task.chain].push_back(context.createRemoveUpdate(task.chain, task.blobId, task.chunkType, task.etag));
    chainTasks[task.chain].push_back(task);
  }

  // Round 1: one atomic multiUpdate per chain, run concurrently.
  {
    std::vector<CoTask<void>> waves;
    waves.reserve(chainOps.size());
    for (auto &[chain, ops] : chainOps) {
      waves.push_back(context.multiUpdate({ops.begin(), ops.end()}, true));
    }
    co_await folly::coro::collectAllRange(std::move(waves));
  }

  // Round 2: retry the siblings that were only aborted because another op on the same
  // chain failed.  Each retried op is an independent single-op update, so they cannot
  // re-abort each other.  UpdateOp has const members (not move-assignable), so retry
  // results are kept in `retryOps` and looked up by index when reporting.
  std::vector<UpdateOp> retryOps;
  std::map<flat::ChainId, std::vector<int>> retryIdxOf;
  for (auto &[chain, ops] : chainOps) {
    auto &idx = retryIdxOf[chain];
    idx.assign(ops.size(), -1);
    auto &ctasks = chainTasks[chain];
    for (size_t j = 0; j < ops.size(); ++j) {
      if (ops[j].abortedByBatch()) {
        idx[j] = (int)retryOps.size();
        retryOps.push_back(context.createRemoveUpdate(chain, ctasks[j].blobId, ctasks[j].chunkType, ctasks[j].etag));
      }
    }
  }
  if (!retryOps.empty()) {
    co_await context.batchUpdate({retryOps.begin(), retryOps.end()}, true);
  }

  // Report the definitive status of every task; a retried op wins for its victim slot.
  for (auto &[chain, ops] : chainOps) {
    auto &ctasks = chainTasks[chain];
    auto &idx = retryIdxOf[chain];
    for (size_t j = 0; j < ops.size(); ++j) {
      const UpdateOp &eff = idx[j] >= 0 ? retryOps[idx[j]] : ops[j];
      onResult(ctasks[j], eff.status());
    }
  }
}

}  // namespace

CoTask<void> StorageClientBlobImpl::removeECBlobsBatched(ExecutionContextWrapper &context,
                                                         flat::ChainId chainId,
                                                         std::span<const ChunkId> blobIds,
                                                         std::span<GcInfo> gcInfos) {
  const size_t n = blobIds.size();
  XLOGF_IF(FATAL, gcInfos.size() != n, "BUG, blobIds/gcInfos size mismatch {} {}", n, gcInfos.size());
  if (n == 0) {
    co_return;
  }

  auto routing = getCurrentRoutingInfo();

  // A blob is removed (its GcChunk dropped) only when every fragment is confirmed
  // gone.  Start optimistic and clear the flag on any unresolved failure.
  std::vector<bool> cleaned(n, true);

  // Phase A: remove fragments, batched by real target chain (blobs use different
  // shuffle seeds, so fragment index does not map to a shared chain).  Batch victims
  // are retried inside the helper.  Any unresolved failure (including an etag mismatch
  // from a concurrent re-encode that took over the fragment slot) clears `cleaned`, so
  // the GcChunk is kept and the GC scanner reconciles it later via removeECFragments.
  {
    std::vector<RemoveOpTask> tasks;
    std::vector<std::pair<size_t, uint32_t>> taskMeta;  // tag -> (blobIdx, fragmentIdx)
    for (size_t b = 0; b < n; ++b) {
      auto ecChains = gcInfos[b].ecChains(routing);
      if (!ecChains) {
        XLOGF(ERR, "Failed to get ec chains of blob {}@{}, {}", blobIds[b], chainId, ecChains.error());
        cleaned[b] = false;
        continue;
      }
      for (auto [fragmentIdx, ecChain] : folly::enumerate(*ecChains)) {
        tasks.push_back({taskMeta.size(), ecChain, blobIds[b], ChunkType::ECFragmentChunk, gcInfos[b].ecEtag});
        taskMeta.push_back({b, (uint32_t)fragmentIdx});
      }
    }
    co_await removeByChainWithRetry(context, std::move(tasks), [&](const RemoveOpTask &task, const Status &status) {
      auto [b, fragmentIdx] = taskMeta[task.tag];
      if (status || status.code() == StorageClientCode::kUpdateChunkNotFound) {
        return;
      }
      cleaned[b] = false;
      XLOGF(ERR,
            "Failed to remove blob {}@{} fragment {}@{}, error {}",
            blobIds[b],
            chainId,
            fragmentIdx,
            task.chain,
            status);
      num_remove_fragments_failed.addSample(1, context.requestTagSet);
    });
  }

  // Phase B: drop the GcChunks of fully-cleaned blobs.  They all live on the CR chain,
  // so they coalesce into one atomic multiUpdate; batch victims are retried so one
  // GcChunk whose etag was taken over by a concurrent encode can't strand the rest.
  // A leftover GcChunk is reclaimed by the GC scanner, so failures are only logged.
  {
    std::vector<RemoveOpTask> tasks;
    for (size_t b = 0; b < n; ++b) {
      if (cleaned[b]) {
        tasks.push_back({b, chainId, blobIds[b], ChunkType::GcChunk, gcInfos[b].gcEtag});
      }
    }
    // Blobs whose fragments weren't all confirmed gone keep their GcChunk for the GC
    // scanner to reclaim later.
    if (auto notCleaned = n - tasks.size(); notCleaned > 0) {
      num_remove_blob_not_cleaned.addSample(notCleaned, context.requestTagSet);
    }
    co_await removeByChainWithRetry(context, std::move(tasks), [&](const RemoveOpTask &task, const Status &status) {
      if (status || status.code() == StorageClientCode::kUpdateChunkNotFound) {
        return;
      }
      XLOGF(ERR, "Failed to remove GcInfo of blob {}@{}, error {}", blobIds[task.tag], chainId, status);
    });
  }

  co_return;
}

namespace {

// Conditional-remove guards and flags are not supported by the blob client (conditional removal
// is owned by the kvcache client); reject ops that set them explicitly instead of silently
// ignoring them. Clean ops in the same call still proceed.
std::vector<RemoveChunksOp *> validateRemoveOps(const std::vector<RemoveChunksOp *> &ops) {
  auto validOps = validateChunkIdRange(ops);
  std::erase_if(validOps, [](RemoveChunksOp *op) {
    if (op->flags == UpdateFlags{} && op->expectedEtag.empty() && op->maxAccessTimestamp == 0) {
      return false;
    }
    XLOGF(ERR,
          "removeChunks op on chain {} range {} sets flags/expectedEtag/maxAccessTimestamp, not supported",
          op->chainId(),
          op->chunkRange());
    setErrorCodeOfOp(op,
                     Status(StorageClientCode::kInvalidArg,
                            "blob removeChunks does not support flags/expectedEtag/maxAccessTimestamp"));
    return true;
  });
  return validOps;
}

}  // namespace

CoTryTask<void> StorageClientBlobImpl::removeChunks(std::span<RemoveChunksOp> removeOps,
                                                    const flat::UserInfo &userInfo,
                                                    const WriteOptions &options,
                                                    std::vector<RemoveChunksOp *> *failedOps) {
  co_await startTransactions(MethodType::removeChunks,
                             removeOps,
                             &StorageClientBlobImpl::removeChunksImpl,
                             userInfo,
                             options,
                             validateRemoveOps,
                             failedOps);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob
