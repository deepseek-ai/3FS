#include <cassert>
#include <folly/container/Enumerate.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <vector>

#include "client/storage/ClientRequestContext.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

InterruptEncodeOp StorageClientBlobImpl::createInterruptEncodeOp(ChainId chainId,
                                                                 ChunkId chunkIdBegin,
                                                                 ChunkId chunkIdEnd,
                                                                 uint32_t maxNumChunkIdsToProcess,
                                                                 void *userCtx) {
  return InterruptEncodeOp(nextRequestId(),
                           chainId,
                           ChunkIdRange{chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess},
                           userCtx);
}

CoTryTask<InterruptEncodeResult> StorageClientBlobImpl::interruptEncodeImpl(ExecutionContextWrapper &context,
                                                                            const InterruptEncodeOp &interrupt) {
  if (!inBlobIdRange(interrupt.range)) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }

  auto range = getChunkIdRange(interrupt.range, ChunkType::GcChunk);
  auto list =
      txnClient_->createListChunksOp(interrupt.chainId(), range.begin, range.end, range.maxNumChunkIdsToProcess);
  co_await context.listChunks({&list, 1});
  if (!list.status()) {
    co_return makeError(list.status());
  }

  InterruptEncodeResult result;
  if (list.result.moreChunksInRange) {
    result.nextRange = interrupt.range;
    result.nextRange->end = getBlobId(list.chunkMetaVec()->back().chunkId);
  }

  std::vector<UpdateOp> updates;
  for (auto &chunk : list.result.chunkMetaVec) {
    XLOGF_IF(FATAL, chunk.inlineData.empty(), "GC Chunk {} doesn't have inline data", chunk.chunkId);
    auto blobId = getBlobId(chunk.chunkId);
    auto gcInfo = GcInfo{};
    CO_RETURN_ON_ERROR(gcInfo.deserialize(interrupt.chainId(), chunk));
    if (gcInfo.started) {
      continue;
    }

    gcInfo.started = true;
    auto newGCEtag = Uuid::random().asString();
    updates.push_back(context.createInlineWrite(interrupt.chainId(),
                                                blobId,
                                                ChunkType::GcChunk,
                                                gcInfo,
                                                UpdateFlags{},
                                                gcInfo.gcEtag,
                                                newGCEtag));
  }
  co_await context.batchUpdate({updates.begin(), updates.end()}, false);

  for (auto &update : updates) {
    auto status = update.status();
    if (!status) {
      XLOGF(WARN, "Failed to start GC {}@{}, error {}", update.chunkId, interrupt.chainId(), status);
      co_return makeError(status);
    }
    result.interrupted.push_back(update.chunkId);
  }

  co_return result;
}

CoTryTask<void> StorageClientBlobImpl::batchInterruptEncode(std::span<InterruptEncodeOp> interruptOps,
                                                            const flat::UserInfo &userInfo,
                                                            const txn::TransactionOptions &options,
                                                            std::vector<InterruptEncodeOp *> *failedIOs) {
  co_await startTransactions(MethodType::batchInterruptEncode,
                             interruptOps,
                             &StorageClientBlobImpl::interruptEncodeImpl,
                             userInfo,
                             options,
                             validateChunkIdRange,
                             failedIOs);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob