#pragma once

#include <folly/Likely.h>

#include "common/serde/CallContext.h"
#include "common/utils/Coroutine.h"
#include "fbs/storage/Common.h"
#include "fbs/storage/Service.h"
#include "storage/service/StorageOperator.h"

namespace hf3fs::storage {

class StorageService : public serde::ServiceWrapper<StorageService, storage::StorageSerde> {
 public:
  StorageService(StorageOperator &storageOperator)
      : storageOperator_(storageOperator) {}

  CoTryTask<BatchReadRsp> batchRead(serde::CallContext &ctx, const BatchReadReq &req);

  CoTryTask<WriteRsp> write(serde::CallContext &ctx, const WriteReq &req);

  CoTryTask<UpdateRsp> update(serde::CallContext &ctx, const UpdateReq &req);

  CoTryTask<QueryLastChunkRsp> queryLastChunk(serde::CallContext &ctx, const QueryLastChunkReq &req);

  CoTryTask<TruncateChunksRsp> truncateChunks(serde::CallContext &ctx, const TruncateChunksReq &req);

  CoTryTask<RemoveChunksRsp> removeChunks(serde::CallContext &ctx, const RemoveChunksReq &req);

  CoTryTask<TargetSyncInfo> syncStart(serde::CallContext &ctx, const SyncStartReq &req);

  CoTryTask<SyncChunkPage> syncScan(serde::CallContext &ctx, const SyncScanReq &req);

  CoTryTask<SyncDoneRsp> syncDone(serde::CallContext &ctx, const SyncDoneReq &req);

  CoTryTask<SpaceInfoRsp> spaceInfo(serde::CallContext &ctx, const SpaceInfoReq &req);

  CoTryTask<CreateTargetRsp> createTarget(serde::CallContext &ctx, const CreateTargetReq &req);

  CoTryTask<OfflineTargetRsp> offlineTarget(serde::CallContext &ctx, const OfflineTargetReq &req);

  CoTryTask<RemoveTargetRsp> removeTarget(serde::CallContext &ctx, const RemoveTargetReq &req);

  CoTryTask<QueryTargetsRsp> queryTargets(serde::CallContext &ctx, const QueryTargetsReq &req);

  CoTryTask<EnableTargetRsp> enableTarget(serde::CallContext &ctx, const EnableTargetReq &req);

  CoTryTask<ChunkEngineUsageRsp> chunkEngineUsage(serde::CallContext &ctx, const ChunkEngineUsageReq &req);

  CoTryTask<QueryChunkRsp> queryChunk(serde::CallContext &ctx, const QueryChunkReq &req);

  CoTryTask<GetAllChunkMetadataRsp> getAllChunkMetadata(serde::CallContext &ctx, const GetAllChunkMetadataReq &req);

  CoTryTask<ListChunksRsp> listChunks(serde::CallContext &ctx, const ListChunksReq &req);

  CoTryTask<MergeQueryChunksRsp> mergeQueryChunks(serde::CallContext &ctx, const MergeQueryChunksReq &req);

  CoTryTask<BatchCopyRsp> batchCopy(serde::CallContext &ctx, const BatchCopyReq &req);

 private:
  void reportReadQueueLatency(serde::CallContext &ctx);
  void reportUpdateQueueLatency(serde::CallContext &ctx);
  void reportDefaultQueueLatency(serde::CallContext &ctx);

 private:
  StorageOperator &storageOperator_;
};

}  // namespace hf3fs::storage
