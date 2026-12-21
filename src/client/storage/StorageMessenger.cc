#include "StorageMessenger.h"

#include <algorithm>
#include <boost/core/ignore_unused.hpp>
#include <concepts>

#include "RpcRdmaSafety.h"
#include "common/serde/ClientContext.h"
#include "common/serde/Service.h"
#include "common/utils/RobinHood.h"
#include "fbs/storage/Common.h"
#include "fbs/storage/Service.h"

namespace hf3fs::storage::client {

StorageMessenger::StorageMessenger(const hf3fs::net::Client::Config &config,
                                   std::function<bool()> keepTransportOnNonRdmaTimeout)
    : keepTransport_(std::move(keepTransportOnNonRdmaTimeout)),
      client_(config) {}

template <typename Req, typename Rsp, auto rpcMethod>
CoTryTask<Rsp> callSerdeRpcMethod(hf3fs::net::Client &client,
                                  bool keepTransportOnNonRdmaTimeout,
                                  const hf3fs::net::AddressList &addresses,
                                  const Req &request,
                                  const net::UserRequestOptions *options,
                                  serde::Timestamp *timestamp) {
  // SAFETY: developers changing storage RPC fields (including nested payloads),
  // transfer modes, or server-side buffer access must review this policy and its
  // timeout tests. A request may keep its connection only if it exposes no caller
  // buffer to unprotected one-sided RDMA after timeout. Check every chained IO;
  // a new remote buffer in a currently message-only request needs a fence too.
  // Decide from the wire payload, not transmission hints or global client options.
  // Unknown request types retain the conservative RDMA lifetime fence.
  bool protectedProtocol = false;
  bool needsFence = true;
  // If read/write protocols gain another RDMA field, update the value-level
  // checks too: existing inline fields do not make the new descriptor safe.
  if constexpr (std::same_as<Req, BatchReadReq>) {
    // Even a zero-length remote buffer is conservatively treated as exposed.
    // Pull requests clear all legacy remote buffers and protect their own lifetime.
    needsFence = std::any_of(request.payloads.begin(), request.payloads.end(), [](const auto &io) {
      return io.rdmabuf.valid();
    });
    protectedProtocol = request.rdmaPull.valid() && !needsFence;
  } else if constexpr (std::same_as<Req, WriteReq> || std::same_as<Req, UpdateReq>) {
    needsFence = false;
    for (const auto *io = &request.payload; io; io = io->next.get()) {
      // Matches StorageOperator's RDMA Read path. Do not trust rdmabuf.valid()
      // or INLINEXMIT_ONLY here: missing inline data still selects that path.
      const bool metadataOnly = io->isRemove() || io->isTruncate() || io->isExtend() || io->isCommit();
      if ((!io->isWrite() && !metadataOnly) || (io->isWrite() && io->length != 0 && io->inlinebuf.data.empty())) {
        needsFence = true;
        break;
      }
    }
    // Preserve the existing protocol-specific exemption; this flag is not a
    // classification of whether the request transfers data.
    if (!addresses.affinity.required && BITFLAGS_CONTAIN(request.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER)) {
      needsFence = false;
      protectedProtocol = true;
    }
  } else if constexpr (std::same_as<Req, QueryLastChunkReq> || std::same_as<Req, RemoveChunksReq> ||
                       std::same_as<Req, TruncateChunksReq> || std::same_as<Req, SpaceInfoReq> ||
                       std::same_as<Req, SyncStartReq> || std::same_as<Req, SyncScanReq> ||
                       std::same_as<Req, SyncDoneReq> || std::same_as<Req, CreateTargetReq> ||
                       std::same_as<Req, OfflineTargetReq> || std::same_as<Req, RemoveTargetReq> ||
                       std::same_as<Req, EnableTargetReq> || std::same_as<Req, QueryChunkReq> ||
                       std::same_as<Req, QueryTargetsReq> || std::same_as<Req, GetAllChunkMetadataReq> ||
                       std::same_as<Req, ListChunksReq> || std::same_as<Req, MergeQueryChunksReq> ||
                       std::same_as<Req, BatchCopyReq>) {
    // Adding RDMA fields (including nested fields) requires removing the request
    // from this unconditional exemption or implementing a reviewed value-level
    // policy. Never weaken the static check just to keep an RPC exempt.
    static_assert(detail::definitelyNoRdmaRemoteBuffer<Req>(),
                  "Message-only RPC may contain RDMA buffers: remove its exemption or add a reviewed timeout policy");
    // These requests expose no caller buffers. syncStart's optional pull has
    // its own lifetime protection; batchCopy moves data between storage nodes.
    needsFence = false;
  }
  if constexpr (std::same_as<Req, SyncStartReq>) {
    protectedProtocol = request.rdmaPull.valid();
  }
  // The rollback switch affects only the new safe-request optimization. Existing
  // protected protocols retain their timeout behavior; unsafe requests still close.
  if (!keepTransportOnNonRdmaTimeout && !protectedProtocol) needsFence = true;
  // Own the options across the nested coroutine and never mutate the caller's
  // options. In particular, a caller cannot disable a required legacy fence.
  auto requestOptions = options ? *options : net::UserRequestOptions{};
  requestOptions.closeTransportOnTimeout = needsFence;
  // A transport retry can detach the waiter from the original QP. For GPU
  // buffers only retry at the storage layer, after that QP has been fenced.
  if (addresses.affinity.required) requestOptions.sendRetryTimes = 0;
  options = &requestOptions;
  auto clientCtx = client.serdeCtx(addresses);
  if (UNLIKELY(addresses.affinity.required && clientCtx.addrs() != addresses)) {
    co_return makeError(StorageClientCode::kNoRDMAInterface, "cannot force GPU transfers onto TCP");
  }

  // These control RPCs check expiry on the server even when the caller does not collect timing metrics.
  serde::Timestamp controlTimestamp;
  if constexpr (std::same_as<Req, SyncStartReq> || std::same_as<Req, SyncScanReq> || std::same_as<Req, SyncDoneReq> ||
                std::same_as<Req, OfflineTargetReq> || std::same_as<Req, GetAllChunkMetadataReq>) {
    if (!timestamp) timestamp = &controlTimestamp;
  }
  auto packedRsp = co_await rpcMethod(clientCtx, request, options, timestamp);

  if (!packedRsp) {
    if constexpr (std::same_as<Req, UpdateReq>) {
      const auto code = packedRsp.error().code();
      if (code == StatusCode::kAccessDenied || code == RPCCode::kRequestRefused || code == RPCCode::kRequestExpired ||
          (request.options.fromResyncWorker && code == StorageClientCode::kBandwidthThrottled)) {
        co_return packedRsp;
      }
    }
    auto timeout = options && options->timeout ? options->timeout.value() : client.options()->timeout;
    XLOGF(ERR,
          "RPC communication error: {}, request: {}, timeout: {}, peer address: {}",
          packedRsp.error(),
          fmt::ptr(&request),
          timeout,
          addresses);
    co_return makeError(packedRsp.error());
  }

  co_return packedRsp;
}

CoTryTask<BatchReadRsp> StorageMessenger::batchRead(const hf3fs::net::AddressList &addresses,
                                                    const BatchReadReq &request,
                                                    const net::UserRequestOptions *options,
                                                    serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<BatchReadReq,
                            BatchReadRsp,
                            hf3fs::storage::StorageSerde<>::batchRead<serde::ClientContext>>(client_,
                                                                                             keepTransport_(),
                                                                                             addresses,
                                                                                             request,
                                                                                             options,
                                                                                             timestamp);
}

CoTryTask<WriteRsp> StorageMessenger::write(const hf3fs::net::AddressList &addresses,
                                            const WriteReq &request,
                                            const net::UserRequestOptions *options,
                                            serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<WriteReq, WriteRsp, hf3fs::storage::StorageSerde<>::write<serde::ClientContext>>(
      client_,
      keepTransport_(),
      addresses,
      request,
      options,
      timestamp);
}

CoTryTask<UpdateRsp> StorageMessenger::update(const hf3fs::net::AddressList &addresses,
                                              const UpdateReq &request,
                                              const net::UserRequestOptions *options,
                                              serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<UpdateReq, UpdateRsp, hf3fs::storage::StorageSerde<>::update<serde::ClientContext>>(
      client_,
      keepTransport_(),
      addresses,
      request,
      options,
      timestamp);
}

CoTryTask<QueryLastChunkRsp> StorageMessenger::queryLastChunk(const hf3fs::net::AddressList &addresses,
                                                              const QueryLastChunkReq &request,
                                                              const net::UserRequestOptions *options,
                                                              serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<QueryLastChunkReq,
                            QueryLastChunkRsp,
                            hf3fs::storage::StorageSerde<>::queryLastChunk<serde::ClientContext>>(client_,
                                                                                                  keepTransport_(),
                                                                                                  addresses,
                                                                                                  request,
                                                                                                  options,
                                                                                                  timestamp);
}

CoTryTask<RemoveChunksRsp> StorageMessenger::removeChunks(const hf3fs::net::AddressList &addresses,
                                                          const RemoveChunksReq &request,
                                                          const net::UserRequestOptions *options,
                                                          serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<RemoveChunksReq,
                            RemoveChunksRsp,
                            hf3fs::storage::StorageSerde<>::removeChunks<serde::ClientContext>>(client_,
                                                                                                keepTransport_(),
                                                                                                addresses,
                                                                                                request,
                                                                                                options,
                                                                                                timestamp);
}

CoTryTask<TruncateChunksRsp> StorageMessenger::truncateChunks(const hf3fs::net::AddressList &addresses,
                                                              const TruncateChunksReq &request,
                                                              const net::UserRequestOptions *options,
                                                              serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<TruncateChunksReq,
                            TruncateChunksRsp,
                            hf3fs::storage::StorageSerde<>::truncateChunks<serde::ClientContext>>(client_,
                                                                                                  keepTransport_(),
                                                                                                  addresses,
                                                                                                  request,
                                                                                                  options,
                                                                                                  timestamp);
}

CoTryTask<SpaceInfoRsp> StorageMessenger::querySpaceInfo(const hf3fs::net::AddressList &addresses,
                                                         const SpaceInfoReq &request,
                                                         const net::UserRequestOptions *options,
                                                         serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<SpaceInfoReq,
                            SpaceInfoRsp,
                            hf3fs::storage::StorageSerde<>::spaceInfo<serde::ClientContext>>(client_,
                                                                                             keepTransport_(),
                                                                                             addresses,
                                                                                             request,
                                                                                             options,
                                                                                             timestamp);
}

CoTryTask<TargetSyncInfo> StorageMessenger::syncStart(const hf3fs::net::AddressList &addresses,
                                                      const SyncStartReq &request,
                                                      const net::UserRequestOptions *options,
                                                      serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<SyncStartReq,
                            TargetSyncInfo,
                            hf3fs::storage::StorageSerde<>::syncStart<serde::ClientContext>>(client_,
                                                                                             keepTransport_(),
                                                                                             addresses,
                                                                                             request,
                                                                                             options,
                                                                                             timestamp);
}

CoTryTask<SyncChunkPage> StorageMessenger::syncScan(const hf3fs::net::AddressList &addresses,
                                                    const SyncScanReq &request,
                                                    const net::UserRequestOptions *options,
                                                    serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<SyncScanReq, SyncChunkPage, hf3fs::storage::StorageSerde<>::syncScan<serde::ClientContext>>(
      client_,
      keepTransport_(),
      addresses,
      request,
      options,
      timestamp);
}

CoTryTask<SyncDoneRsp> StorageMessenger::syncDone(const hf3fs::net::AddressList &addresses,
                                                  const SyncDoneReq &request,
                                                  const net::UserRequestOptions *options,
                                                  serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<SyncDoneReq, SyncDoneRsp, hf3fs::storage::StorageSerde<>::syncDone<serde::ClientContext>>(
      client_,
      keepTransport_(),
      addresses,
      request,
      options,
      timestamp);
}

CoTryTask<CreateTargetRsp> StorageMessenger::createTarget(const hf3fs::net::AddressList &addresses,
                                                          const CreateTargetReq &request,
                                                          const net::UserRequestOptions *options,
                                                          serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<CreateTargetReq,
                            CreateTargetRsp,
                            hf3fs::storage::StorageSerde<>::createTarget<serde::ClientContext>>(client_,
                                                                                                keepTransport_(),
                                                                                                addresses,
                                                                                                request,
                                                                                                options,
                                                                                                timestamp);
}

CoTryTask<OfflineTargetRsp> StorageMessenger::offlineTarget(const hf3fs::net::AddressList &addresses,
                                                            const OfflineTargetReq &request,
                                                            const net::UserRequestOptions *options,
                                                            serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<OfflineTargetReq,
                            OfflineTargetRsp,
                            hf3fs::storage::StorageSerde<>::offlineTarget<serde::ClientContext>>(client_,
                                                                                                 keepTransport_(),
                                                                                                 addresses,
                                                                                                 request,
                                                                                                 options,
                                                                                                 timestamp);
}

CoTryTask<RemoveTargetRsp> StorageMessenger::removeTarget(const hf3fs::net::AddressList &addresses,
                                                          const RemoveTargetReq &request,
                                                          const net::UserRequestOptions *options,
                                                          serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<RemoveTargetReq,
                            RemoveTargetRsp,
                            hf3fs::storage::StorageSerde<>::removeTarget<serde::ClientContext>>(client_,
                                                                                                keepTransport_(),
                                                                                                addresses,
                                                                                                request,
                                                                                                options,
                                                                                                timestamp);
}

CoTryTask<EnableTargetRsp> StorageMessenger::enableTarget(const hf3fs::net::AddressList &addresses,
                                                          const EnableTargetReq &request,
                                                          const net::UserRequestOptions *options,
                                                          serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<EnableTargetReq,
                            EnableTargetRsp,
                            hf3fs::storage::StorageSerde<>::enableTarget<serde::ClientContext>>(client_,
                                                                                                keepTransport_(),
                                                                                                addresses,
                                                                                                request,
                                                                                                options,
                                                                                                timestamp);
}

CoTryTask<QueryChunkRsp> StorageMessenger::queryChunk(const hf3fs::net::AddressList &addresses,
                                                      const QueryChunkReq &request,
                                                      const net::UserRequestOptions *options,
                                                      serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<QueryChunkReq,
                            QueryChunkRsp,
                            hf3fs::storage::StorageSerde<>::queryChunk<serde::ClientContext>>(client_,
                                                                                              keepTransport_(),
                                                                                              addresses,
                                                                                              request,
                                                                                              options,
                                                                                              timestamp);
}

CoTryTask<QueryTargetsRsp> StorageMessenger::queryTargets(const hf3fs::net::AddressList &addresses,
                                                          const QueryTargetsReq &request,
                                                          const net::UserRequestOptions *options,
                                                          serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<QueryTargetsReq,
                            QueryTargetsRsp,
                            hf3fs::storage::StorageSerde<>::queryTargets<serde::ClientContext>>(client_,
                                                                                                keepTransport_(),
                                                                                                addresses,
                                                                                                request,
                                                                                                options,
                                                                                                timestamp);
}

CoTryTask<GetAllChunkMetadataRsp> StorageMessenger::getAllChunkMetadata(const hf3fs::net::AddressList &addresses,
                                                                        const GetAllChunkMetadataReq &request,
                                                                        const net::UserRequestOptions *options,
                                                                        serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<GetAllChunkMetadataReq,
                            GetAllChunkMetadataRsp,
                            hf3fs::storage::StorageSerde<>::getAllChunkMetadata<serde::ClientContext>>(client_,
                                                                                                       keepTransport_(),
                                                                                                       addresses,
                                                                                                       request,
                                                                                                       options,
                                                                                                       timestamp);
}

CoTryTask<ListChunksRsp> StorageMessenger::listChunks(const hf3fs::net::AddressList &addresses,
                                                      const ListChunksReq &request,
                                                      const net::UserRequestOptions *options,
                                                      serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<ListChunksReq,
                            ListChunksRsp,
                            hf3fs::storage::StorageSerde<>::listChunks<serde::ClientContext>>(client_,
                                                                                              keepTransport_(),
                                                                                              addresses,
                                                                                              request,
                                                                                              options,
                                                                                              timestamp);
}

CoTryTask<MergeQueryChunksRsp> StorageMessenger::mergeQueryChunks(const hf3fs::net::AddressList &addresses,
                                                                  const MergeQueryChunksReq &request,
                                                                  const net::UserRequestOptions *options,
                                                                  serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<MergeQueryChunksReq,
                            MergeQueryChunksRsp,
                            hf3fs::storage::StorageSerde<>::mergeQueryChunks<serde::ClientContext>>(client_,
                                                                                                    keepTransport_(),
                                                                                                    addresses,
                                                                                                    request,
                                                                                                    options,
                                                                                                    timestamp);
}

CoTryTask<BatchCopyRsp> StorageMessenger::batchCopy(const hf3fs::net::AddressList &addresses,
                                                    const BatchCopyReq &request,
                                                    const net::UserRequestOptions *options,
                                                    serde::Timestamp *timestamp) {
  return callSerdeRpcMethod<BatchCopyReq,
                            BatchCopyRsp,
                            hf3fs::storage::StorageSerde<>::batchCopy<serde::ClientContext>>(client_,
                                                                                             keepTransport_(),
                                                                                             addresses,
                                                                                             request,
                                                                                             options,
                                                                                             timestamp);
}

net::AddressList StorageMessenger::selectAddresses(const hf3fs::flat::NodeInfo &nodeInfo) const {
  // Pass all RDMA addresses of the node: the net layer picks a healthy one and
  // fails over between them (endpoint rotation is no longer needed here).
  return net::AddressList::from(flat::extractAllAddresses(nodeInfo.app.serviceGroups, net::Address::Type::RDMA));
}

}  // namespace hf3fs::storage::client
