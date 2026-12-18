#include "gc_worker/service/GcWorkerServer.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>

#include "common/app/ApplicationBase.h"
#include "fbs/mgmtd/HeartbeatInfo.h"
#include "gc_worker/service/GcWorkerService.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::gc_worker::server {
GcWorkerServer::GcWorkerServer(const Config &config)
    : net::Server(config.base()),
      config_(config) {}

GcWorkerServer::~GcWorkerServer() { XLOGF(INFO, "Destroying GcWorkerServer"); }

Result<Void> GcWorkerServer::beforeStart() {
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
  mgmtdClient_->updateHeartbeatPayload(flat::GcWorkerHeartbeatInfo{});
  folly::coro::blockingWait(mgmtdClient_->start(&tpg().bgThreadPool().randomPick()));
  auto mgmtdClientRefreshRes =
      folly::coro::blockingWait(mgmtdClient_->refreshRoutingInfo(/*force=*/false, "gc_worker_startup"));
  XLOGF_IF(FATAL,
           !mgmtdClientRefreshRes,
           "Failed to refresh initial routing info! Res: {}",
           mgmtdClientRefreshRes.error());
  mgmtdClientForServer_ = std::make_shared<::hf3fs::client::MgmtdClientForServer>(mgmtdClient_);

  // Lightweight StorageClient for spaceInfo queries (capacity computation).
  storageClient_ = storage::client::StorageClient::create(ClientId::random(appInfo().hostname),
                                                          config_.service().storage_client(),
                                                          *mgmtdClientForServer_,
                                                          &tpg().bgThreadPool().randomPick());
  XLOGF_IF(FATAL, !storageClient_, "Failed to create storage client!");

  // KvCacheClient for blob listing and removal.
  kvCacheClient_ = std::make_shared<kvcache::KvCacheClient>(config_.service().kvcache_client(),
                                                            config_.service().storage_client(),
                                                            *mgmtdClientForServer_);
  auto kvStartRes = kvCacheClient_->start(folly::getKeepAliveToken(tpg().bgThreadPool().randomPick()));
  if (!kvStartRes) {
    XLOGF(ERR, "Failed to start KvCacheClient: {}", kvStartRes.error());
    return makeError(kvStartRes.error());
  }

  operator_ = std::make_unique<GcWorkerOperator>(*this, config_.service());

  auto appInfo = this->appInfo();
  XLOGF_IF(FATAL, !appInfo.nodeId, "Invalid nodeId {}", appInfo.nodeId);
  RETURN_ON_ERROR(addSerdeService(std::make_unique<GcWorkerService>(*operator_), true));
  RETURN_ON_ERROR(addSerdeService(coreService_));

  return Void{};
}

Result<Void> GcWorkerServer::beforeStop() {
  operator_->stop().scheduleOn(&tpg().procThreadPool().randomPick()).start().wait();
  operator_.reset();
  return Void{};
}

Result<Void> GcWorkerServer::afterStop() {
  // Stop mgmtd client FIRST to ensure no more config updates can arrive.
  // This prevents a deadlock where kvCacheClient_->stop() tries to remove a
  // ConfigCallbackGuard (acquiring ConfigBase::mutex_) while a concurrent
  // config update holds the same mutex during callback execution.
  folly::coro::blockingWait([this]() -> CoTask<void> {
    if (mgmtdClient_) {
      co_await mgmtdClient_->stop();
      mgmtdClient_.reset();
    }
  }());
  if (kvCacheClient_) {
    kvCacheClient_->stop();
    kvCacheClient_.reset();
  }
  if (storageClient_) {
    storageClient_->stop();
    storageClient_.reset();
  }
  if (backgroundClient_) {
    backgroundClient_->stopAndJoin();
    backgroundClient_.reset();
  }
  return Void{};
}

}  // namespace hf3fs::gc_worker::server
