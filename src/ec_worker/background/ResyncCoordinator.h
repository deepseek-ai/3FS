#pragma once

#include "client/mgmtd/MgmtdClient.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Coroutine.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "ec_worker/service/EcWorkerData.h"
#include "ec_worker/utils/ResyncUtils.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::ec_worker::server {
struct EcWorkerOperatorImpl;

enum class ResyncAction {
  CONTINUE = 0,
  NEED_SLEEP = 1,
  TERMINATE = 2,
};

CoTryTask<ResyncAction> runResyncStep(DynamicCoroutinesPool &pool,
                                      CancellationToken cancel,
                                      CoTryTask<ResyncAction> step);

class ResyncCoordinator {
 public:
  ResyncCoordinator(EcWorkerOperatorImpl *impl,
                    flat::ChainId chainId,
                    flat::CrEcMappingId mappingId,
                    flat::NodeId storageNodeId);

  CoTryTask<ResyncAction> handle();
  CoTask<void> start();
  void stop();
  bool terminated();
  bool ownsChain() const;

  enum class CheckPoint {
    Begin = 0,
    GetChainInfo,
    GetTargetInfo,
    GetNodeInfo,
    DisableEcTarget,
    InterruptEncode,
    SelectRecoveryDisk,
    CreateRecoveryTarget,
    CreateRecoveryChain,
    ListECBlobs,
    ReconstructRecoveryTarget,
    GetRecoveryTargetInfo,
    RemoveFromRecoveryChain,
    OfflineRecoveryTarget,
    ReenableRecoveryTarget,
    AddIntoEcChain,
    RotateLastSrv,
    RefreshRoutingInfo,
    End,
  };

#ifndef NDEBUG
  static auto &faultInjectionEnabled() {
    static std::array<std::atomic<bool>, (size_t)CheckPoint::End> value;
    return value;
  }

  static auto &faultInjectionCount() {
    static std::array<std::atomic<size_t>, (size_t)CheckPoint::End> counts;
    return counts;
  }
#endif

 protected:
  struct ResyncContext {
    std::shared_ptr<client::RoutingInfo> routingInfo{};
    flat::ChainInfo ecChainInfo{};
    flat::TargetId ecTargetId{};
    flat::TargetInfo targetInfo{};
    flat::NodeInfo nodeInfo{};
  };

  CoTask<void> run();
  CoTryTask<ResyncAction> initialize();

  CoTryTask<ResyncContext> prepareContext(bool refresh);

  CoTryTask<Void> persistData(const EcWorkerChainData &data);

  CoTryTask<ResyncAction> checkEcChainState(EcWorkerChainData &data, const ResyncContext &ctx);

  CoTryTask<ResyncAction> createRecoveryTarget(EcWorkerChainData &data, const ResyncContext &ctx);
  CoTryTask<bool> recoveryDiskFailed(const EcWorkerChainData &data);

  CoTryTask<ResyncAction> reconstructRecoveryTarget(EcWorkerChainData &data, const ResyncContext &ctx);

  CoTryTask<ResyncAction> enableRecoveryTarget(EcWorkerChainData &data, const ResyncContext &ctx);

 private:
  EcWorkerOperatorImpl *impl_;
  flat::ChainId chainId_;
  flat::CrEcMappingId mappingId_;
  flat::NodeId storageNodeId_;
  ResyncUtils utils_;
  std::shared_ptr<client::MgmtdClient> mgmtdClient_{nullptr};
  std::shared_ptr<storage::client::blob::StorageClientBlobImpl> storageClient_{nullptr};
  std::atomic<bool> terminated_{false};
  CancellationSource cancel_;
};
}  // namespace hf3fs::ec_worker::server
