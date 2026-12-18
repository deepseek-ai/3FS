#include "MetaCacheDirectoryServer.h"

#include <algorithm>
#include <fmt/format.h>
#include <folly/experimental/coro/BlockingWait.h>

#include "MetaCacheDirectoryService.h"
#include "fbs/mgmtd/HeartbeatInfo.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::meta_cache_directory::server {

MetaCacheDirectoryServer::MetaCacheDirectoryServer(const Config &config)
    : net::Server(config.base()),
      config_(config) {}

MetaCacheDirectoryServer::~MetaCacheDirectoryServer() { stopAndJoin(); }

Result<Void> MetaCacheDirectoryServer::beforeStart() {
  // This daemon consumes live remote configuration through NewCoreService.
  // It must be launched by TwoPhaseApplication, which supplies the application.
  if (!appInfo().app) {
    return makeError(StatusCode::kInvalidArg, "Meta Cache Directory requires an application launcher");
  }
  if (!appInfo().nodeId) {
    return makeError(StatusCode::kInvalidArg, "Meta Cache Directory requires a node ID");
  }
  const auto &service = config_.service();
  if (service.fdb().clusterFile().empty() || service.fdb().readonly())
    return makeError(StatusCode::kInvalidArg, "directory requires writable FDB");

  size_t directoryGroups = 0;
  size_t directoryGroup = 0;
  net::AddressList addresses;
  for (size_t index = 0; index < config_.base().groups_length(); ++index) {
    const auto &group = config_.base().groups(index);
    if (group.services().contains("MetaCacheDirectorySerde")) {
      ++directoryGroups;
      directoryGroup = index;
      if (group.network_type() != net::Address::RDMA)
        return makeError(StatusCode::kInvalidConfig, "directory requires an RDMA service group");
      addresses = net::AddressList::from(groups()[index]->addressList());
    }
  }

  if (directoryGroups != 1 || addresses.empty())
    return makeError(StatusCode::kInvalidConfig, "directory requires a nonempty RDMA service endpoint list");
  if (service.cache_nodes().empty())
    return makeError(StatusCode::kInvalidConfig, "cache_nodes must list the directory node IDs");
  const auto owned = service.ownedShards(appInfo().nodeId);
  if (owned.empty())
    return makeError(StatusCode::kInvalidConfig, fmt::format("node {} does not own any cache shard", appInfo().nodeId));
  const auto tables = service.ownedShardTables(appInfo().nodeId);
  XLOGF(INFO,
        "Cache directory memory plan: node={} shards={} tables={} table_bytes={} total_table_bytes={}",
        appInfo().nodeId,
        owned.size(),
        tables.size(),
        Layout::shardBytes(),
        tables.size() * Layout::shardBytes());

  kvEngine_ = kv::HybridKvEngine::fromFdb(service.fdb(), "meta_cache_directory");
  // Lifecycle observations and recovery bounds always use the safe control DB,
  // even if the service's business FDB configuration enables risky reads.
  control_ = std::make_unique<ControlStore>(kvEngine_->controlEngine());

  shards_.reserve(owned.size());
  // Several logical shards may share one table and registration state machine;
  // each still runs its own lifecycle against its own control record.
  for (const auto &table : tables) {
    auto state = DirectoryShard::create(addresses, table, service.max_registrations(), service.max_clients());
    if (!state) {
      XLOGF(ERR,
            "Cache directory table allocation failed: node={} first_shard={} table_bytes={} total_table_bytes={} "
            "error={}",
            appInfo().nodeId,
            table.front(),
            Layout::shardBytes(),
            tables.size() * Layout::shardBytes(),
            state.error());
    }
    RETURN_ON_ERROR(state);
    for (auto shardId : table)
      shards_.push_back(std::make_unique<ShardLifecycle>(*state, shardId, *control_, fdbHealth_, service));
  }

  backgroundClient_ = std::make_unique<net::Client>(config_.service().background_client());
  RETURN_ON_ERROR(backgroundClient_->start());
  auto ctxCreator = [this](net::AddressList addrs) { return backgroundClient_->serdeCtx(std::move(addrs)); };
  mgmtdClient_ = std::make_shared<hf3fs::client::MgmtdClient>(
      appInfo().clusterId,
      std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(std::move(ctxCreator)),
      config_.service().mgmtd_client());
  mgmtdClient_->setAppInfoForHeartbeat(appInfo());
  coreService_ = std::make_shared<core::NewCoreService>(appInfo().app, core::configAdminValidator(mgmtdClient_));
  std::weak_ptr<core::NewCoreService> core = coreService_;
  mgmtdClient_->setServerConfigListener([core](const String &content, const String &description) -> Result<Void> {
    if (auto service = core.lock()) {
      return service->updateConfig(content, description);
    }
    return makeError(StatusCode::kConfigUpdateFailed, "Meta Cache Directory core service stopped");
  });
  mgmtdClient_->setServerConfigStatusGetter([core] {
    auto service = core.lock();
    return service ? service->getConfigStatus() : ConfigStatus::NORMAL;
  });

  mgmtdClient_->updateHeartbeatPayload(flat::MetaCacheDirectoryHeartbeatInfo{});
  folly::coro::blockingWait(mgmtdClient_->start(&tpg().bgThreadPool().randomPick()));
  RETURN_ON_ERROR(folly::coro::blockingWait(mgmtdClient_->refreshRoutingInfo(false, "meta_cache_directory_startup")));

  // The RDMA group registers this service for both dispatch tables and the
  // listener owns IBConnect + IOWorker socket adoption. The service keeps every
  // shard's MR and state machine alive until sockets have drained.
  readSessions_ = std::make_shared<ReadSessionStore>(owned, service.read_session_ttl());
  // Groups of 8 threads, each with its own executor; never more groups than threads.
  const auto &poolConfig = service.read_session_pool();
  const auto executorGroups = std::max<uint32_t>(1, poolConfig.threads_num() / 8);
  readSessionPool_ = std::make_unique<DynamicCoroutinesPool>(poolConfig, "ReadSession", executorGroups);
  RETURN_ON_ERROR(readSessionPool_->start());
  groups()[directoryGroup]->setCoroutinesPoolGetter(
      [this](const serde::MessagePacket<> &packet) -> DynamicCoroutinesPool * {
        return MetaCacheDirectoryService::usesReadSessionPool(packet.serviceId, packet.methodId)
                   ? readSessionPool_.get()
                   : nullptr;
      });
  MetaCacheDirectoryService::ShardMap contexts;
  contexts.reserve(shards_.size());
  for (const auto &shard : shards_) contexts.emplace(shard->shard(), shard->table());
  RETURN_ON_ERROR(addSerdeService(std::make_unique<MetaCacheDirectoryService>(
                                      std::move(contexts),
                                      [this] {
                                        return fdbHealth_.check(config_.service().health_timeout(),
                                                                config_.service().control_check_interval());
                                      },
                                      readSessions_),
                                  true));
  RETURN_ON_ERROR(addSerdeService(coreService_, true));
  return Void{};
}

Result<Void> MetaCacheDirectoryServer::afterStart() {
  // The RPC service must listen before the lifecycle loop may install WRITE_ONLY.
  // Initial standby, activation and all later recoveries use this same loop.
  fdbHealth_.start(config_.service().control_check_interval());
  backgroundRunner_ = std::make_unique<BackgroundRunner>(tpg().bgThreadPool());
  for (auto &shard : shards_) {
    const auto started = shard->startBackground(*backgroundRunner_);
    XLOGF_IF(FATAL, !started, "Failed to start directory background tasks for shard {}", shard->shard());
  }
  const auto started = backgroundRunner_->start(
      "ReadSessionSweep",
      [store = readSessions_]() -> CoTask<void> {
        store->sweep(BootClock::now());
        co_return;
      },
      config_.service().read_session_sweep_interval_getter());
  XLOGF_IF(FATAL, !started, "Failed to start the read-session sweep");
  return Void{};
}

Result<Void> MetaCacheDirectoryServer::beforeStop() {
  // Each lifecycle finishes its own retirement before returning. Keep the RPC
  // service, tables and FDB alive while stopAll joins all control and cleanup
  // work, including unknown control submissions. No separate shutdown driver
  // competes with the lifecycle loop.
  for (auto &shard : shards_) shard->stopping();
  if (backgroundRunner_) {
    folly::coro::blockingWait(backgroundRunner_->stopAll());
    backgroundRunner_.reset();
  }
  return Void{};
}

Result<Void> MetaCacheDirectoryServer::afterStop() {
  shards_.clear();
  // The RPC service has stopped; drain any read-session request still queued or running.
  if (readSessionPool_) {
    readSessionPool_->stopAndJoin();
    readSessionPool_.reset();
  }
  readSessions_.reset();
  control_.reset();
  kvEngine_.reset();
  if (mgmtdClient_) {
    folly::coro::blockingWait(mgmtdClient_->stop());
    mgmtdClient_.reset();
  }
  if (backgroundClient_) {
    backgroundClient_->stopAndJoin();
    backgroundClient_.reset();
  }
  return Void{};
}

}  // namespace hf3fs::meta_cache_directory::server
