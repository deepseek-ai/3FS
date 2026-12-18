#include <folly/logging/xlog.h>

#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

ListECBlobs StorageClientBlobImpl::createListECBlobs(ChainId chainId,
                                                     ChunkId chunkIdBegin,
                                                     ChunkId chunkIdEnd,
                                                     uint32_t maxNumChunkIdsToProcess,
                                                     void *userCtx) {
  return ListECBlobs(chainId, ChunkIdRange{chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess}, userCtx);
}

CoTryTask<BlobList> StorageClientBlobImpl::listECBlobsImpl(ExecutionContextWrapper &context,
                                                           const ListECBlobs &listECBlobs) {
  if (!inBlobIdRange(listECBlobs.chunkRange())) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }

  auto metaRange = getChunkIdRange(listECBlobs.range, ChunkType::MetaChunk);
  auto list = txnClient_->createListChunksOp(listECBlobs.chainId(),
                                             metaRange.begin,
                                             metaRange.end,
                                             metaRange.maxNumChunkIdsToProcess);
  co_await context.listChunks({&list, 1});
  if (!list.status()) {
    co_return makeError(list.status());
  }

  BlobList blobList;
  if (list.result.moreChunksInRange) {
    blobList.nextRange = listECBlobs.chunkRange();
    blobList.nextRange->end = getBlobId(list.result.chunkMetaVec.back().chunkId);
  }
  blobList.blobs.reserve(list.result.chunkMetaVec.size());
  for (auto &chunk : list.result.chunkMetaVec) {
    XLOGF_IF(FATAL, chunk.inlineData.empty(), "Blob Meta Chunk {} doesn't have inline data", chunk.chunkId);
    auto blobId = getBlobId(chunk.chunkId);
    auto blobMeta = BlobMeta{};
    CO_RETURN_ON_ERROR(blobMeta.deserialize(listECBlobs.chainId(), chunk));
    blobList.blobs.push_back({blobId, blobMeta});
  }
  co_return blobList;
}

CoTryTask<void> StorageClientBlobImpl::listECBlobs(std::span<ListECBlobs> listOps,
                                                   const flat::UserInfo &userInfo,
                                                   const ReadOptions &options,
                                                   std::vector<ListECBlobs *> *failedOps) {
  co_await startTransactions(MethodType::listECBlobs,
                             listOps,
                             &StorageClientBlobImpl::listECBlobsImpl,
                             userInfo,
                             options,
                             validateChunkIdRange,
                             failedOps);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob