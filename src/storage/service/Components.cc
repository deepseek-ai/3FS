#include "storage/service/Components.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>

#include "client/storage/StorageClient.h"
#include "common/app/ApplicationBase.h"
#include "common/monitor/Recorder.h"
#include "common/utils/LogCommands.h"
#include "core/new_service/NewCoreService.h"
#include "fmt/format.h"
#include "storage/event/Event.h"
#include "storage/service/RemoteChunkReader.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::storage {
namespace {

constexpr std::string_view kRoutingInfoListenerName = "Components";
monitor::ValueRecorder targetStateRecorder{"storage.target_state", std::nullopt, false};

}  // namespace

Components::Components(const Config &config)
    : config(config),
      rdmabufPool(config.buffer_pool()),
      storageTargets(config.targets(), targetMap),
      topChunks(config.top_chunks()),
      hotChunkCache(config.hot_chunk_cache()),
      aioReadWorker(config.aio_read_worker()),
      rdmaPullSender(config.rdma_pull()),
      messenger(config.forward_client(), [&config] { return config.keep_transport_on_non_rdma_timeout(); }),
      syncMessenger(config.forward_client(), [&config] { return config.keep_transport_on_non_rdma_timeout(); }),
      resyncWorker(config.sync_worker(), *this),
      verifyWorker(config.verify_worker(), *this),
      checkWorker(config.check_worker(), *this),
      dumpWorker(config.dump_worker(), *this),
      allocateWorker(config.allocate_worker(), *this),
      syncMetaKvWorker(config.sync_meta_kv_worker(), *this),
      reliableForwarding(config.reliable_forwarding(), *this),
      readPool(config.coroutines_pool_read(), "ReadPool"),
      writePool(config.coroutines_pool_update(), "WritePool"),
      syncPool(config.coroutines_pool_sync(), "SyncPool"),
      // Keep a slot for internal RPCs without a scheduling UID.
      defaultPool(config.coroutines_pool_default(), "DefaultPool", 1, false, 1),
      storageOperator(config.storage(), *this),
      reliableUpdate(config.reliable_update(), *this),
      remoteReader(*this) {
  targetMap.setOnStaleRoutingInfo([this] { triggerRoutingInfoRefresh("chain_version_stale"); });
}

Result<Void> Components::start(const flat::AppInfo &appInfo, net::ThreadPoolGroup &tpg) {
  this->appInfo = appInfo;

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start rdmabufPool", rdmabufPool.init(tpg.procThreadPool()));

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start readPool", readPool.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start writePool", writePool.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start syncPool", syncPool.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start defaultPool", defaultPool.start());

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start messenger", messenger.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start syncMessenger", syncMessenger.start("SyncMsgr"));
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start reliableForwarding", reliableForwarding.init());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start storageTargets", storageTargets.load(tpg.procThreadPool()));
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start aioReadWorker", aioReadWorker.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start dumpWorker", dumpWorker.start(appInfo.nodeId));
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start allocateWorker", allocateWorker.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start syncMetaKvWorker", syncMetaKvWorker.start());

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start mgmtdClient", startMgmtdClient(appInfo, tpg.bgThreadPool().randomPick()));

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start resyncWorker", resyncWorker.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start verifyWorker", verifyWorker.start());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO,
                              "Start checkWorker",
                              checkWorker.start(storageTargets.targetPaths(),
                                                storageTargets.diskInfos(),
                                                config.targets().meta_rocksdb_path()));

  remoteClient = client::StorageClient::create(ClientId::random(),
                                               config.remote_storage_client(),
                                               *mgmtdClient.load(),
                                               &tpg.bgThreadPool().randomPick());
  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start remoteReader", remoteReader.init());

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start storageOperator", storageOperator.init(storageTargets.targetPaths().size()));

  RETURN_ON_ERROR_LOG_WRAPPED(INFO, "Start waitRoutingInfo", waitRoutingInfo(appInfo));
  return Void{};
}

Result<Void> Components::startMgmtdClient(const flat::AppInfo &appInfo, folly::CPUThreadPoolExecutor &executor) {
  // 1. init mgdtd client.
  if (!netClient) {
    netClient = std::make_unique<net::Client>(config.client());
    RETURN_AND_LOG_ON_ERROR(netClient->start());
  }
  if (mgmtdClient.load() == nullptr) {
    auto stubFactory =
        std::make_unique<hf3fs::stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(hf3fs::stubs::ClientContextCreator{
            [&](net::AddressList addr) { return netClient->serdeCtx(std::move(addr)); }});
    mgmtdClient = std::make_shared<hf3fs::client::MgmtdClientForServer>(appInfo.clusterId,
                                                                        std::move(stubFactory),
                                                                        config.mgmtd());
  }
  auto clusterId = std::string(appInfo.clusterId);
  auto nodeId = appInfo.nodeId.toUnderType();
  mgmtdClient.load()->setHeartbeatFailureCallback(
      [clusterId = std::move(clusterId), nodeId](Duration elapsed, Duration threshold) {
        ImportantEvent(ImportantEvent::Type::HeartbeatFailure, "mgmtd_client")
            .addField("cluster_id", clusterId)
            .addField("node_id", nodeId)
            .addField("elapsed_ms", elapsed.asMs().count())
            .addField("threshold_ms", threshold.asMs().count())
            .addMetricTag(monitor::TagKey::kTag, "heartbeat")
            .reportBeforeFatal();
      });
  mgmtdClient.load()->setAppInfoForHeartbeat(appInfo);
  if (this->coreService) {
    std::weak_ptr<core::NewCoreService> weakCoreService = this->coreService;
    mgmtdClient.load()->setConfigListener(
        [weakCoreService](const String &configContent, const String &configDesc) -> Result<Void> {
          if (auto coreService = weakCoreService.lock()) {
            return coreService->updateConfig(configContent, configDesc);
          } else {
            return makeError(StatusCode::kConfigUpdateFailed, "core service is dead!");
          }
        });
    mgmtdClient.load()->setConfigStatusGetter([weakCoreService]() -> ConfigStatus {
      if (auto coreService = weakCoreService.lock()) {
        return coreService->getConfigStatus();
      } else {
        return ConfigStatus::NORMAL;
      }
    });
  } else {
    mgmtdClient.load()->setConfigListener(ApplicationBase::updateConfig);
  }

  // 2. wait target offline.
  auto currentMap = targetMap.snapshot();
  updateHeartbeatPayload(*currentMap, true);
  folly::coro::blockingWait(mgmtdClient.load()->start(&executor));
  for (auto sleep = 0;; ++sleep) {
    if (sleep) {
      XLOGF(WARNING, "Waiting for target offline in routing info...");
      std::this_thread::sleep_for(1000_ms);
    }

    folly::coro::blockingWait(mgmtdClient.load()->heartbeat());
    auto copy = currentMap->clone();
    auto refreshResult =
        folly::coro::blockingWait(mgmtdClient.load()->refreshRoutingInfo(false, "storage_server_startup"));
    if (UNLIKELY(!refreshResult)) {
      XLOGF(ERR, "refresh routing info error {}", refreshResult.error());
      continue;
    }
    auto result = copy->updateRouting(mgmtdClient.load()->getRoutingInfo(), false);
    if (UNLIKELY(!result)) {
      XLOGF(ERR, "get and parse routing info error {}", result.error());
      continue;
    }
    bool needWaiting = false;
    for (auto &[targetId, target] : copy->getTargets()) {
      if (target.publicState == flat::PublicTargetState::SERVING ||
          target.publicState == flat::PublicTargetState::SYNCING ||
          target.publicState == flat::PublicTargetState::WAITING) {
        XLOGF(WARNING, "waiting for chain {} target {}", targetId, serde::toJsonString(target));
        needWaiting = true;
        break;
      }
    }
    if (!needWaiting) {
      break;
    }
  }
  return Void{};
}

Result<Void> Components::waitRoutingInfo(const flat::AppInfo &appInfo) {
  // 3. set listener.
  targetMap.setUpdateCallback([this](const TargetMap &map) { updateHeartbeatPayload(map); });
  RETURN_AND_LOG_ON_ERROR(refreshRoutingInfo());
  folly::coro::blockingWait(mgmtdClient.load()->heartbeat());
  XLOGF(INFO, "Initial target map: {}", serde::toJsonString(targetMap.snapshot()->getTargets()));
  bool succ = mgmtdClient.load()->addRoutingInfoListener(std::string{kRoutingInfoListenerName},
                                                         [this](auto) { refreshRoutingInfo(); });
  if (UNLIKELY(!succ)) {
    auto msg = fmt::format("node {} addRoutingInfoListener failed!", appInfo.nodeId);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }
  return Void{};
}

Result<Void> Components::refreshRoutingInfo() { return targetMap.updateRouting(mgmtdClient.load()->getRoutingInfo()); }

Result<Void> Components::stopAndJoin(CPUExecutorGroup &executor) {
  LOG_COMMAND(INFO, "Stop remoteReader", remoteReader.stopAndJoin());
  if (remoteClient) {
    LOG_COMMAND(INFO, "Stop remoteClient", remoteClient->stop());
  }
  LOG_COMMAND(INFO, "Stop hotChunkCache", hotChunkCache.stopAndJoin());
  LOG_COMMAND(INFO, "Stop syncMetaKvWorker", syncMetaKvWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop allocateWorker", allocateWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop dumpWorker", dumpWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop checkWorker", checkWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop verifyWorker", verifyWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop resyncWorker", resyncWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop storageOperator", storageOperator.stopAndJoin());
  LOG_COMMAND(INFO, "Stop reliableForwarding", reliableForwarding.stopAndJoin());
  // In-flight resync/forwarding tasks can still enqueue local reads while draining.
  LOG_COMMAND(INFO, "Stop aioReadWorker", aioReadWorker.stopAndJoin());
  LOG_COMMAND(INFO, "Stop messenger", messenger.stopAndJoin());
  LOG_COMMAND(INFO, "Stop syncMessenger", syncMessenger.stopAndJoin());
  targetMap.setUpdateCallback([](auto) {});
  XLOGF(INFO, "Send offline state");
  if (auto mgmtd = mgmtdClient.load()) {
    mgmtd->removeRoutingInfoListener(kRoutingInfoListenerName);
    updateHeartbeatPayload(*targetMap.snapshot(), true);
    folly::coro::blockingWait(mgmtd->heartbeat());
  }
  LOG_COMMAND(INFO, "Stop routingStore", stopMgmtdClient());

  LOG_COMMAND(INFO, "Stop readPool", readPool.stopAndJoin());
  LOG_COMMAND(INFO, "Stop writePool", writePool.stopAndJoin());
  LOG_COMMAND(INFO, "Stop syncPool", syncPool.stopAndJoin());
  LOG_COMMAND(INFO, "Stop defaultPool", defaultPool.stopAndJoin());

  LOG_COMMAND(INFO, "Reset target map", targetMap.release());
  LOG_COMMAND(INFO, "Clear rdmabufPool", rdmabufPool.clear(executor));
  if (config.speed_up_quit()) {
    LOG_COMMAND(INFO, "Skip reliableUpdate cache destruction", reliableUpdate.speedUpQuit());
    for (auto &engine : storageTargets.engines()) {
      engine->speed_up_quit();
    }
  }
  return Void{};
}

Result<Void> Components::stopMgmtdClient() {
  if (mgmtdClient.load()) {
    folly::coro::blockingWait(mgmtdClient.load()->stop());
  }
  // mgmtdClient.store(nullptr);
  if (netClient) {
    netClient->stopAndJoin();
  }
  netClient.reset();
  return Void{};
}

Result<robin_hood::unordered_set<std::string>> Components::getActiveClientsList() {
  auto result = folly::coro::blockingWait(mgmtdClient.load()->listClientSessions(/*onlyHeartbeats=*/true));
  RETURN_AND_LOG_ON_ERROR(result);
  if (result->bootstrapping) {
    auto msg = fmt::format("mgmtd is bootstrapping, skip");
    XLOG(WARNING, msg);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }

  robin_hood::unordered_set<std::string> activeClients;
  for (auto &client : result->sessions) {
    activeClients.emplace(std::move(client.clientId));
  }
  return Result<robin_hood::unordered_set<std::string>>(std::move(activeClients));
}

void Components::triggerHeartbeatIfNeed() {
  if (triggerHeartbeatFlag.exchange(0)) {
    mgmtdClient.load()->triggerHeartbeat();
  }
  if (refreshRoutingInfoFlag.exchange(0)) {
    triggerRoutingInfoRefresh("reliable_forward_stale");
  }
}

void Components::triggerRoutingInfoRefresh(std::string_view reason) {
  if (auto client = mgmtdClient.load()) {
    auto result = client->triggerRoutingInfoRefresh(reason);
    if (result.hasError()) {
      XLOGF(WARN, "failed to schedule routing info refresh ({}): {}", reason, result.error());
    }
  }
}

void Components::followChainRouting(const ChainRouting &routing, std::string_view refreshReason) {
  auto known = targetMap.snapshot()->getChainVersion(routing.vChainId.chainId);
  if (!known || *known >= routing.vChainId.chainVer) {
    return;
  }
  // Other chains have probably changed as well: only a snapshot catches up on those.
  triggerRoutingInfoRefresh(refreshReason);
  if (config.storage().follow_peer_chain_routing()) {
    IGNORE_RESULT(targetMap.updateChainRouting(routing));
  }
}

void Components::updateHeartbeatPayload(const TargetMap &targetMap, bool offline /* = false */) {
  flat::StorageHeartbeatInfo heartbeat;
  for (auto &[targetId, target] : targetMap.getTargets()) {
    flat::LocalTargetInfo targetInfo;
    targetInfo.targetId = targetId;
    targetInfo.localState = offline ? flat::LocalTargetState::OFFLINE : target.localState;
    targetInfo.diskIndex = target.diskIndex;
    targetInfo.lowSpace = target.lowSpace;
    targetInfo.disabled = target.disabled;
    targetInfo.disabledTimestamp = target.disabledTimestamp;
    auto tag = monitor::instanceTagSet(fmt::format("{}", targetId));
    targetStateRecorder.set(uint32_t(target.localState), tag);
    if (targetInfo.localState != flat::LocalTargetState::OFFLINE) {
      targetInfo.usedSize = target.storageTarget->usedSize();
      targetInfo.chainVersion = target.vChainId.chainVer;
    }
    targetInfo.chainId = target.chainId;
    heartbeat.targets.push_back(targetInfo);
  }
  mgmtdClient.load()->updateHeartbeatPayload(heartbeat);

  // Only trigger an extra heartbeat if the payload has actually changed.
  // This avoids heartbeat storms when routing info version bumps frequently
  // (e.g., during EC completion) but this node's target states are unchanged.
  bool changed = false;
  {
    auto lock = std::lock_guard(lastHeartbeatPayloadMu_);
    if (heartbeat.targets != lastHeartbeatPayload_) {
      lastHeartbeatPayload_ = std::move(heartbeat.targets);
      changed = true;
    }
  }
  if (changed) {
    ++triggerHeartbeatFlag;
  }
}

}  // namespace hf3fs::storage
