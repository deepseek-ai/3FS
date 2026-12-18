#include "MgmtdServer.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>

#include "common/app/ApplicationBase.h"
#include "common/serde/MessagePacket.h"
#include "core/app/ServerEnv.h"
#include "core/service/CoreService.h"
#include "fbs/mgmtd/MgmtdServiceBase.h"
#include "fdb/HybridKvEngine.h"
#include "service/MgmtdService.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::mgmtd {

MgmtdServer::MgmtdServer(const Config &config)
    : net::Server(config.base()),
      config_(config),
      heartbeatPool_(config_.service().coroutines_pool_heartbeat(), "MgmtdHeartbeatPool"),
      routingInfoPool_(config_.service().coroutines_pool_routing_info(), "MgmtdRoutingInfoPool") {}

MgmtdServer::~MgmtdServer() { stopAndJoin(); }

DynamicCoroutinesPool *MgmtdServer::poolForMethod(uint16_t methodId) {
  switch (methodId) {
    case MgmtdServiceBase<>::heartbeatMethodId:
      return &heartbeatPool_;
    case MgmtdServiceBase<>::getRoutingInfoMethodId:
      return &routingInfoPool_;
    // Deliberately not pooled: the confirmation round of a follower's RoutingInfoRelay, at most one
    // in flight per follower, answers for all the requests waiting there. In the routing info pool
    // it would be refused along with a herd of clients, and every request waiting for it would go
    // back to the primary; under the processing limit it is only refused when the whole server is.
    case MgmtdServiceBase<>::getRoutingInfoForRelayMethodId:
      return nullptr;
    default:
      return nullptr;
  }
}

Result<Void> MgmtdServer::beforeStart() {
  auto env = std::make_shared<core::ServerEnv>();
  env->setAppInfo(appInfo());
  XLOGF_IF(FATAL, !kvEngine_, "Should construct kv engine before server");
  env->setKvEngine(kvEngine_);
  env->setMgmtdStubFactory(std::make_shared<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(serdeCtxCreator()));
  env->setBackgroundExecutor(&tpg().bgThreadPool());
  // Both Core services run only while this server's mgmtd operator is alive.
  auto validateAdmin = [this](uint32_t peerIP, const flat::UserInfo &user, Duration budget) {
    return mgmtdOperator_->authorizeConfigUpdate(peerIP, user, budget);
  };
  if (appInfo().app) {
    coreService_ = std::make_shared<core::NewCoreService>(appInfo().app, validateAdmin);
    env->setCoreService(coreService_);
    std::weak_ptr<core::NewCoreService> weakCoreService = coreService_;
    env->setConfigUpdater([weakCoreService](const String &configContent, const String &configDesc) -> Result<Void> {
      if (auto coreService = weakCoreService.lock()) {
        return coreService->updateConfig(configContent, configDesc);
      } else {
        return makeError(StatusCode::kConfigUpdateFailed, "core service is dead!");
      }
    });
    env->setConfigValidater([weakCoreService](const String &configContent, const String &configDesc) -> Result<Void> {
      if (auto coreService = weakCoreService.lock()) {
        return coreService->validateConfig(configContent, configDesc);
      } else {
        return makeError(StatusCode::kConfigUpdateFailed, "core service is dead!");
      }
    });
    RETURN_ON_ERROR(addSerdeService(coreService_));
  } else {
    env->setConfigUpdater(ApplicationBase::updateConfig);
    env->setConfigValidater(ApplicationBase::validateConfig);
    RETURN_ON_ERROR(addSerdeService(std::make_unique<core::CoreService>(validateAdmin)));
  }

  mgmtdOperator_ = std::make_unique<MgmtdOperator>(std::move(env), config_.service(), serdeCtxCreator());
  RETURN_ON_ERROR(addSerdeService(std::make_unique<MgmtdService>(*mgmtdOperator_)));

  RETURN_ON_ERROR(heartbeatPool_.start());
  RETURN_ON_ERROR(routingInfoPool_.start());

  // Pooled requests bypass the global processing limit; each pool's bounded
  // queue is their only admission control.  Heartbeats are liveness-critical
  // and must not be starved under overload; routing info fetches are the most
  // expensive RPCs, so a thundering herd is refused fast at the pool instead
  // of occupying the whole processor budget.
  groups().front()->setCoroutinesPoolGetter([this](const serde::MessagePacket<> &packet) -> DynamicCoroutinesPool * {
    if (packet.serviceId != MgmtdServiceBase<>::kServiceID) {
      return nullptr;
    }
    return poolForMethod(packet.methodId);
  });

  mgmtdOperator_->start();
  return Void{};
}

Result<Void> MgmtdServer::afterStop() {
  mgmtdOperator_.reset();  // stop all background tasks
  heartbeatPool_.stopAndJoin();
  routingInfoPool_.stopAndJoin();
  return Void{};
}

Result<Void> MgmtdServer::start(const flat::AppInfo &appInfo, std::shared_ptr<kv::IKVEngine> kvEngine) {
  kvEngine_ = std::move(kvEngine);
  return net::Server::start(appInfo);
}

}  // namespace hf3fs::mgmtd
