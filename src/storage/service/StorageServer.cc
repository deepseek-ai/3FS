#include "storage/service/StorageServer.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/WithCancellation.h>
#include <folly/logging/xlog.h>
#include <sys/prctl.h>

#include "client/mgmtd/IMgmtdClientForServer.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/Result.h"
#include "core/service/CoreService.h"
#include "storage/service/ReliableForwarding.h"
#include "storage/service/StorageService.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::storage {

StorageServer::StorageServer(const Components::Config &config)
    : net::Server(config.base()),
      components_(config) {}

StorageServer::~StorageServer() {
  stopAndJoin();
  XLOGF(INFO, "Destructor StorageServer");
}

Result<Void> StorageServer::beforeStart() {
  RETURN_AND_LOG_ON_ERROR(addSerdeService(std::make_unique<StorageService>(components_.storageOperator), true));
  auto validate = [this](uint32_t peerIP, const flat::UserInfo &user, Duration budget) {
    return core::validateConfigAdmin(components_.mgmtdClient.load(), peerIP, user, budget);
  };
  if (appInfo().app) {
    components_.coreService = std::make_shared<core::NewCoreService>(appInfo().app, validate);
    RETURN_AND_LOG_ON_ERROR(addSerdeService(components_.coreService));
  } else {
    RETURN_AND_LOG_ON_ERROR(addSerdeService(std::make_unique<core::CoreService>(validate)));
  }
  const std::string serviceName{StorageService::kServiceName};
  for (const auto &group : groups()) {
    if (!group->serviceNameList().contains(serviceName)) {
      continue;
    }
    const bool primary = group == groups().front();
    group->setCoroutinesPoolGetter([this, primary](const serde::MessagePacket<> &packet) {
      if (packet.serviceId == StorageSerde<>::kServiceID) {
        return &components_.getCoroutinesPool(packet.methodId);
      }
      return primary ? &components_.defaultPool : nullptr;
    });
    if (!primary) {
      groups().front()->setCoroutinesPoolGetter([this](const auto &) { return &components_.defaultPool; });
    }
    break;
  }

  RETURN_AND_LOG_ON_ERROR(components_.start(appInfo(), tpg()));
  return Void{};
}

Result<Void> StorageServer::afterStart() {
  // NOTE: the process name (/proc/self/comm) is limited to 15 characters by the kernel,
  // so use a short prefix to leave room for the node id.
  auto name = fmt::format("storage_{}", appInfo().nodeId.toUnderType());
  prctl(PR_SET_NAME, name.c_str());
  XLOGF(INFO, "Set process name to {}", name);
  return Void{};
}

Result<Void> StorageServer::beforeStop() {
  components_.readPool.stopKeyedAdmission();
  components_.writePool.stopKeyedAdmission();
  components_.syncPool.stopKeyedAdmission();
  components_.defaultPool.stopKeyedAdmission();
  components_.remoteReader.beforeStop();
  components_.reliableUpdate.beforeStop();
  components_.reliableForwarding.beforeStop();
  components_.targetMap.offlineTargets(Path{});
  if (auto mgmtd = components_.mgmtdClient.load()) {
    folly::coro::blockingWait(mgmtd->heartbeat());
  }
  XLOGF(INFO, "offline all targets because of stop");
  return Void{};
}

Result<Void> StorageServer::afterStop() {
  RETURN_AND_LOG_ON_ERROR(components_.stopAndJoin(tpg().procThreadPool()));
  return Void{};
}

hf3fs::Result<Void> StorageServer::start(const flat::AppInfo &info,
                                         std::unique_ptr<::hf3fs::net::Client> client,
                                         std::shared_ptr<::hf3fs::client::IMgmtdClientForServer> mgmtdClient) {
  components_.netClient = std::move(client);
  components_.mgmtdClient = mgmtdClient;
  return net::Server::start(info);
}

}  // namespace hf3fs::storage
