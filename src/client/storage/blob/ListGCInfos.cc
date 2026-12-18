#include <folly/logging/xlog.h>
#include <string>

#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

ListGCInfos StorageClientBlobImpl::createListGCInfos(ChainId chainId,
                                                     ChunkId chunkIdBegin,
                                                     ChunkId chunkIdEnd,
                                                     uint32_t maxNumChunkIdsToProcess,
                                                     void *userCtx) {
  return ListGCInfos(chainId, ChunkIdRange{chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess}, userCtx);
}

CoTryTask<GcInfoList> StorageClientBlobImpl::listGCInfosImpl(ExecutionContextWrapper &context,
                                                             const ListGCInfos &listGCInfos) {
  if (!inBlobIdRange(listGCInfos.chunkRange())) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }

  auto gcRange = getChunkIdRange(listGCInfos.range, ChunkType::GcChunk);
  auto list = txnClient_->createListChunksOp(listGCInfos.chainId(),
                                             gcRange.begin,
                                             gcRange.end,
                                             gcRange.maxNumChunkIdsToProcess);
  co_await context.listChunks({&list, 1});
  if (!list.status()) {
    co_return makeError(list.status());
  }

  GcInfoList gcInfoList;
  gcInfoList.gcInfos.reserve(list.result.chunkMetaVec.size());
  if (list.result.moreChunksInRange) {
    gcInfoList.nextRange = listGCInfos.range;
    gcInfoList.nextRange->end = getBlobId(list.result.chunkMetaVec.back().chunkId);
  }

  for (auto &chunk : list.result.chunkMetaVec) {
    XLOGF_IF(FATAL, chunk.inlineData.empty(), "GC Chunk {} doesn't have inline data", chunk.chunkId);
    auto blobId = getBlobId(chunk.chunkId);
    auto gcInfo = GcInfo{};
    CO_RETURN_ON_ERROR(gcInfo.deserialize(listGCInfos.chainId(), chunk));
    gcInfoList.gcInfos.push_back({getBlobId(chunk.chunkId), gcInfo});
  }
  co_return gcInfoList;
}

CoTryTask<void> StorageClientBlobImpl::listGCInfos(std::span<ListGCInfos> listOps,
                                                   const flat::UserInfo &userInfo,
                                                   const ReadOptions &options,
                                                   std::vector<ListGCInfos *> *failedOps) {
  co_await startTransactions(MethodType::listGCInfos,
                             listOps,
                             &StorageClientBlobImpl::listGCInfosImpl,
                             userInfo,
                             options,
                             validateChunkIdRange,
                             failedOps);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob