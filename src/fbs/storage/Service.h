#pragma once

#include <array>

#include "common/serde/Service.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage {

// SAFETY: protocol changes must follow the timeout/RDMA maintenance contract
// beside callSerdeRpcMethod in client/storage/StorageMessenger.cc and update its tests.
SERDE_SERVICE(StorageSerde, 3) {
  // Read-only methods (callable under the read-only whitelist); other methods not
  // listed default to write (rejected under the read-only whitelist).
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 8>{1, 5, 10, 12, 13, 14, 21, 23};
  // Admin methods (only callable from the admin whitelist): createTarget(11),
  // offlineTarget(16), removeTarget(17), enableTarget(20), plus the server/ops-only replication and
  // migration paths — syncStart(8) / syncDone(9) / syncScan(22) are only sent storage-to-storage
  // (ResyncWorker), and batchCopy(15) only by the migration_main service (whose
  // hosts must be in the admin list already for meta startMigration etc.); a forged
  // call from a compromised rw client could disrupt sync state or overwrite chunks.
  // Note offlineTarget is also sent storage-to-storage (ResyncWorker on fatal sync
  // events), so ALL storage nodes must be in the admin list.
  // truncateChunks(6) / removeChunks(7) stay plain writes: FUSE and meta clients
  // call them directly on the truncate / remove paths.
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 8>{8, 9, 11, 15, 16, 17, 20, 22};
  SERDE_SERVICE_METHOD(batchRead, 1, BatchReadReq, BatchReadRsp);
  SERDE_SERVICE_METHOD(write, 2, WriteReq, WriteRsp);
  SERDE_SERVICE_METHOD(update, 3, UpdateReq, UpdateRsp);
  SERDE_SERVICE_METHOD(queryLastChunk, 5, QueryLastChunkReq, QueryLastChunkRsp);
  SERDE_SERVICE_METHOD(truncateChunks, 6, TruncateChunksReq, TruncateChunksRsp);
  SERDE_SERVICE_METHOD(removeChunks, 7, RemoveChunksReq, RemoveChunksRsp);
  SERDE_SERVICE_METHOD(syncStart, 8, SyncStartReq, TargetSyncInfo);
  SERDE_SERVICE_METHOD(syncDone, 9, SyncDoneReq, SyncDoneRsp);
  SERDE_SERVICE_METHOD(spaceInfo, 10, SpaceInfoReq, SpaceInfoRsp);
  SERDE_SERVICE_METHOD(createTarget, 11, CreateTargetReq, CreateTargetRsp);
  SERDE_SERVICE_METHOD(queryChunk, 12, QueryChunkReq, QueryChunkRsp);
  SERDE_SERVICE_METHOD(getAllChunkMetadata, 13, GetAllChunkMetadataReq, GetAllChunkMetadataRsp);
  SERDE_SERVICE_METHOD(listChunks, 14, ListChunksReq, ListChunksRsp);
  SERDE_SERVICE_METHOD(batchCopy, 15, BatchCopyReq, BatchCopyRsp);
  SERDE_SERVICE_METHOD(offlineTarget, 16, OfflineTargetReq, OfflineTargetRsp);
  SERDE_SERVICE_METHOD(removeTarget, 17, RemoveTargetReq, RemoveTargetRsp);
  SERDE_SERVICE_METHOD(queryTargets, 18, QueryTargetsReq, QueryTargetsRsp);
  // SERDE_SERVICE_METHOD(disableTarget, 19, DisableTargetReq, DisableTargetRsp);
  SERDE_SERVICE_METHOD(enableTarget, 20, EnableTargetReq, EnableTargetRsp);
  SERDE_SERVICE_METHOD(chunkEngineUsage, 21, ChunkEngineUsageReq, ChunkEngineUsageRsp);
  SERDE_SERVICE_METHOD(syncScan, 22, SyncScanReq, SyncChunkPage);
  SERDE_SERVICE_METHOD(mergeQueryChunks, 23, MergeQueryChunksReq, MergeQueryChunksRsp);
};

}  // namespace hf3fs::storage
