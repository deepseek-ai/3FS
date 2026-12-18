#pragma once

#include <functional>
#include <span>
#include <vector>

#include "common/net/Client.h"
#include "common/net/RequestOptions.h"
#include "common/serde/MessagePacket.h"
#include "common/utils/Address.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

class StorageMessenger {
 public:
  // The network config and anything captured by the policy must outlive this messenger.
  StorageMessenger(
      const hf3fs::net::Client::Config &config,
      std::function<bool()> keepTransportOnNonRdmaTimeout = [] { return true; });

  Result<Void> start(const std::string &name = "StorageMsgr") { return client_.start(name); }

  void stopAndJoin() { client_.stopAndJoin(); }

  hf3fs::net::ThreadPoolGroup &getThreadPoolGroup() { return client_.tpg(); }

  net::RDMAPullReceiver &rdmaPullReceiver() const { return client_.rdmaPullReceiver(); }

  CoTryTask<BatchReadRsp> batchRead(const hf3fs::net::AddressList &addresses,
                                    const BatchReadReq &request,
                                    const net::UserRequestOptions *options = nullptr,
                                    serde::Timestamp *timestamp = nullptr);

  CoTryTask<WriteRsp> write(const hf3fs::net::AddressList &addresses,
                            const WriteReq &request,
                            const net::UserRequestOptions *options = nullptr,
                            serde::Timestamp *timestamp = nullptr);

  CoTryTask<UpdateRsp> update(const hf3fs::net::AddressList &addresses,
                              const UpdateReq &request,
                              const net::UserRequestOptions *options = nullptr,
                              serde::Timestamp *timestamp = nullptr);

  CoTryTask<QueryLastChunkRsp> queryLastChunk(const hf3fs::net::AddressList &addresses,
                                              const QueryLastChunkReq &request,
                                              const net::UserRequestOptions *options = nullptr,
                                              serde::Timestamp *timestamp = nullptr);

  CoTryTask<RemoveChunksRsp> removeChunks(const hf3fs::net::AddressList &addresses,
                                          const RemoveChunksReq &request,
                                          const net::UserRequestOptions *options = nullptr,
                                          serde::Timestamp *timestamp = nullptr);

  CoTryTask<TruncateChunksRsp> truncateChunks(const hf3fs::net::AddressList &addresses,
                                              const TruncateChunksReq &request,
                                              const net::UserRequestOptions *options = nullptr,
                                              serde::Timestamp *timestamp = nullptr);

  CoTryTask<SpaceInfoRsp> querySpaceInfo(const hf3fs::net::AddressList &addresses,
                                         const SpaceInfoReq &request,
                                         const net::UserRequestOptions *options = nullptr,
                                         serde::Timestamp *timestamp = nullptr);

  CoTryTask<TargetSyncInfo> syncStart(const hf3fs::net::AddressList &addresses,
                                      const SyncStartReq &request,
                                      const net::UserRequestOptions *options = nullptr,
                                      serde::Timestamp *timestamp = nullptr);

  CoTryTask<SyncChunkPage> syncScan(const hf3fs::net::AddressList &addresses,
                                    const SyncScanReq &request,
                                    const net::UserRequestOptions *options = nullptr,
                                    serde::Timestamp *timestamp = nullptr);

  CoTryTask<SyncDoneRsp> syncDone(const hf3fs::net::AddressList &addresses,
                                  const SyncDoneReq &request,
                                  const net::UserRequestOptions *options = nullptr,
                                  serde::Timestamp *timestamp = nullptr);

  CoTryTask<CreateTargetRsp> createTarget(const hf3fs::net::AddressList &addresses,
                                          const CreateTargetReq &request,
                                          const net::UserRequestOptions *options = nullptr,
                                          serde::Timestamp *timestamp = nullptr);

  CoTryTask<OfflineTargetRsp> offlineTarget(const hf3fs::net::AddressList &addresses,
                                            const OfflineTargetReq &request,
                                            const net::UserRequestOptions *options = nullptr,
                                            serde::Timestamp *timestamp = nullptr);

  CoTryTask<RemoveTargetRsp> removeTarget(const hf3fs::net::AddressList &addresses,
                                          const RemoveTargetReq &request,
                                          const net::UserRequestOptions *options = nullptr,
                                          serde::Timestamp *timestamp = nullptr);

  CoTryTask<QueryTargetsRsp> queryTargets(const hf3fs::net::AddressList &addresses,
                                          const QueryTargetsReq &request,
                                          const net::UserRequestOptions *options = nullptr,
                                          serde::Timestamp *timestamp = nullptr);

  CoTryTask<EnableTargetRsp> enableTarget(const hf3fs::net::AddressList &addresses,
                                          const EnableTargetReq &request,
                                          const net::UserRequestOptions *options = nullptr,
                                          serde::Timestamp *timestamp = nullptr);

  CoTryTask<QueryChunkRsp> queryChunk(const hf3fs::net::AddressList &addresses,
                                      const QueryChunkReq &request,
                                      const net::UserRequestOptions *options = nullptr,
                                      serde::Timestamp *timestamp = nullptr);

  CoTryTask<GetAllChunkMetadataRsp> getAllChunkMetadata(const hf3fs::net::AddressList &addresses,
                                                        const GetAllChunkMetadataReq &request,
                                                        const net::UserRequestOptions *options = nullptr,
                                                        serde::Timestamp *timestamp = nullptr);

  CoTryTask<ListChunksRsp> listChunks(const hf3fs::net::AddressList &addresses,
                                      const ListChunksReq &request,
                                      const net::UserRequestOptions *options = nullptr,
                                      serde::Timestamp *timestamp = nullptr);

  CoTryTask<MergeQueryChunksRsp> mergeQueryChunks(const hf3fs::net::AddressList &addresses,
                                                  const MergeQueryChunksReq &request,
                                                  const net::UserRequestOptions *options = nullptr,
                                                  serde::Timestamp *timestamp = nullptr);

  CoTryTask<BatchCopyRsp> batchCopy(const hf3fs::net::AddressList &addresses,
                                    const BatchCopyReq &request,
                                    const net::UserRequestOptions *options = nullptr,
                                    serde::Timestamp *timestamp = nullptr);

  // All RDMA addresses of the node (may be empty); the net layer handles
  // per-address health tracking and failover.
  net::AddressList selectAddresses(const hf3fs::flat::NodeInfo &nodeInfo) const;

 private:
  std::function<bool()> keepTransport_;
  hf3fs::net::Client client_;
};

}  // namespace hf3fs::storage::client
