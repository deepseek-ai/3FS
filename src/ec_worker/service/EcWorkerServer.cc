#include "ec_worker/service/EcWorkerServer.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>

#include "common/app/ApplicationBase.h"
#include "ec_worker/service/EcWorkerService.h"
#include "fbs/mgmtd/HeartbeatInfo.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::ec_worker::server {
EcWorkerServer::EcWorkerServer(const Config &config)
    : net::Server(config.base()),
      config_(config) {}

EcWorkerServer::~EcWorkerServer() { XLOGF(INFO, "Destroying EcWorkerServer"); }

Result<Void> EcWorkerServer::beforeStart() {
  if (!backgroundClient_) {
    backgroundClient_ = std::make_unique<net::Client>(config_.service().background_client());
    RETURN_ON_ERROR(backgroundClient_->start());
  }

  if (!mgmtdClient_) {
    auto ctxCreator = [this](net::AddressList addr) { return backgroundClient_->serdeCtx(std::move(addr)); };
    mgmtdClient_ = std::make_shared<::hf3fs::client::MgmtdClient>(
        appInfo().clusterId,
        std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(std::move(ctxCreator)),
        config_.service().mgmtd_client());
  }

  coreService_ = std::make_shared<core::NewCoreService>(appInfo().app, core::configAdminValidator(mgmtdClient_));
  std::weak_ptr<core::NewCoreService> weakCoreService = coreService_;
  mgmtdClient_->setAppInfoForHeartbeat(appInfo());
  mgmtdClient_->setServerConfigListener(
      [weakCoreService](const String &configContent, const String &configDesc) -> Result<Void> {
        if (auto coreService = weakCoreService.lock()) {
          return coreService->updateConfig(configContent, configDesc);
        } else {
          return makeError(StatusCode::kConfigUpdateFailed, "core service is dead!");
        }
      });
  mgmtdClient_->setServerConfigStatusGetter([weakCoreService]() -> ConfigStatus {
    if (auto coreService = weakCoreService.lock()) {
      return coreService->getConfigStatus();
    } else {
      return ConfigStatus::NORMAL;
    }
  });
  mgmtdClient_->updateHeartbeatPayload(flat::EcWorkerHeartbeatInfo{});
  folly::coro::blockingWait(mgmtdClient_->start(&tpg().bgThreadPool().randomPick(), /*startBackground=*/false));
  auto mgmtdClientRefreshRes =
      folly::coro::blockingWait(mgmtdClient_->refreshRoutingInfo(/*force=*/false, "ec_worker_startup"));
  XLOGF_IF(FATAL,
           !mgmtdClientRefreshRes,
           "Failed to refresh initial routing info! Res: {}",
           mgmtdClientRefreshRes.error());
  mgmtdClientForServer_ = std::make_shared<::hf3fs::client::MgmtdClientForServer>(mgmtdClient_);

  storageClient_ = storage::client::StorageClient::create(ClientId::random(appInfo().hostname),
                                                          config_.service().storage_client(),
                                                          *mgmtdClientForServer_,
                                                          &tpg().bgThreadPool().randomPick());
  XLOGF_IF(FATAL, !storageClient_, "Failed to create storage client!");

  operator_ = std::make_unique<EcWorkerOperator>(*this, config_.service());

  auto appInfo = this->appInfo();
  XLOGF_IF(FATAL, !appInfo.nodeId, "Invalid nodeId {}", appInfo.nodeId);
  RETURN_ON_ERROR(addSerdeService(std::make_unique<EcWorkerService>(*operator_), true));
  RETURN_ON_ERROR(addSerdeService(coreService_));
  folly::coro::blockingWait(mgmtdClient_->startBackgroundTasks());

  return Void{};
}

Result<Void> EcWorkerServer::beforeStop() {
  operator_->stop().scheduleOn(&tpg().procThreadPool().randomPick()).start().wait();
  operator_.reset();
  return Void{};
}

Result<Void> EcWorkerServer::afterStop() {
  if (storageClient_) {
    storageClient_->stop();
    storageClient_.reset();
  }
  folly::coro::blockingWait([this]() -> CoTask<void> {
    if (mgmtdClient_) {
      co_await mgmtdClient_->stop();
      mgmtdClient_.reset();
    }
  }());
  if (backgroundClient_) {
    backgroundClient_->stopAndJoin();
    backgroundClient_.reset();
  }
  return Void{};
}

}  // namespace hf3fs::ec_worker::server
