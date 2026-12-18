#include "meta/service/MetaServer.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "client/mgmtd/RoutingInfo.h"
#include "common/app/AppInfo.h"
#include "common/app/ApplicationBase.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/Result.h"
#include "core/service/CoreService.h"
#include "fbs/meta/Service.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fdb/HybridKvEngine.h"
#include "meta/components/ChainAllocator.h"
#include "meta/service/MetaOperator.h"
#include "meta/service/MetaSerdeService.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::meta::server {
namespace {

// The root access policy trusts the Meta hosts themselves. Loopback can only
// originate on this host; the rest comes from the MetaSerde listener addresses
// this process advertises plus every active Meta node in mgmtd routing info.
std::vector<std::string> collectRootAccessMetaIps(const std::vector<flat::ServiceGroupInfo> &serviceGroups,
                                                  const std::shared_ptr<client::ICommonMgmtdClient> &mgmtd) {
  std::set<std::string> ips{"127.0.0.0/8"};
  auto add = [&](const net::Address &addr) {
    if (addr.type != net::Address::UNIX && addr.ip != 0) {
      ips.insert(addr.ipStr());
    }
  };
  for (const auto &addr : flat::extractAddresses(serviceGroups,
                                                 MetaSerde<>::kServiceName,
                                                 std::nullopt,
                                                 /*applyRemoteFilter=*/false)) {
    add(addr);
  }
  if (mgmtd) {
    if (auto routing = mgmtd->getRoutingInfo()) {
      auto services = routing->getServiceBy(
          flat::selectNodeByType(flat::NodeType::META) && flat::selectActiveNode(),
          [](const client::ServiceInfo &service) { return service.name == MetaSerde<>::kServiceName; });
      for (const auto &service : services) {
        for (const auto &addr : service.endpoints) {
          add(addr);
        }
      }
    }
  }
  return {ips.begin(), ips.end()};
}

}  // namespace

MetaServer::MetaServer(const MetaServer::Config &config)
    : net::Server(config.base()),
      config_(config) {}

MetaServer::~MetaServer() {
  XLOGF(INFO, "Destructor MetaServer");
  // The base destructor runs after these members are gone and can no longer
  // dispatch to our shutdown hooks.
  stopAndJoin();
}

Result<Void> MetaServer::start(const flat::AppInfo &info) {
  auto result = net::Server::start(info);
  // Startup may have launched cache workers before a later component failed.
  // Stop them while their engine, clients and executors are still available.
  if (!result) stopAndJoin();
  return result;
}

Result<Void> MetaServer::beforeStart() {
  if (!backgroundClient_) {
    backgroundClient_ = std::make_unique<net::Client>(config_.background_client());
    RETURN_ON_ERROR(backgroundClient_->start());
  }
  if (!mgmtdClient_) {
    auto ctxCreator = [this](net::AddressList addr) { return backgroundClient_->serdeCtx(std::move(addr)); };
    mgmtdClient_ = std::make_shared<::hf3fs::client::MgmtdClientForServer>(
        appInfo().clusterId,
        std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(std::move(ctxCreator)),
        config_.mgmtd_client());
  }

  mgmtdClient_->setAppInfoForHeartbeat(appInfo());
  if (appInfo().app) {
    coreService_ = std::make_shared<core::NewCoreService>(appInfo().app, core::configAdminValidator(mgmtdClient_));
    std::weak_ptr<core::NewCoreService> weakCoreService = coreService_;
    mgmtdClient_->setConfigListener(
        [weakCoreService](const String &configContent, const String &configDesc) -> Result<Void> {
          if (auto coreService = weakCoreService.lock()) {
            return coreService->updateConfig(configContent, configDesc);
          } else {
            return makeError(StatusCode::kConfigUpdateFailed, "core service is dead!");
          }
        });
    mgmtdClient_->setConfigStatusGetter([weakCoreService]() -> ConfigStatus {
      if (auto coreService = weakCoreService.lock()) {
        return coreService->getConfigStatus();
      } else {
        return ConfigStatus::NORMAL;
      }
    });
    RETURN_ON_ERROR(addSerdeService(coreService_));
  } else {
    mgmtdClient_->setConfigListener(ApplicationBase::updateConfig);
    RETURN_ON_ERROR(addSerdeService(std::make_unique<core::CoreService>(core::configAdminValidator(mgmtdClient_))));
  }
  mgmtdClient_->updateHeartbeatPayload(flat::MetaHeartbeatInfo{});
  folly::coro::blockingWait(mgmtdClient_->start(&tpg().bgThreadPool().randomPick()));
  auto mgmtdClientRefreshRes =
      folly::coro::blockingWait(mgmtdClient_->refreshRoutingInfo(/*force=*/false, "meta_server_startup"));
  XLOGF_IF(FATAL, !mgmtdClientRefreshRes, "Failed to refresh initial routing info!");

  // init service groups.
  if (!kvEngine_) {
    kvEngine_ = kv::HybridKvEngine::from(config_.kv_engine(), config_.use_memkv(), config_.fdb(), "meta");
  }

  // The cache protocol's write side is not optional: once this binary runs on
  // every meta node, directory shards may be brought up at any time. MemKV
  // supports the same control records and fences, so the cache runs there too.
  const bool useMemKV =
      kv::HybridKvEngine::selectConfig(config_.kv_engine(), config_.use_memkv(), config_.fdb()).useMemKV;
  RETURN_ON_ERROR(folly::coro::blockingWait(setupCache()));

  storageClient_ = storage::client::StorageClient::create(ClientId::random(appInfo().hostname),
                                                          config_.storage_client(),
                                                          *mgmtdClient_,
                                                          &tpg().bgThreadPool().randomPick());
  XLOGF_IF(FATAL, !storageClient_, "Failed to create storage client!");

  // Optionally create extra clients dedicated to GC chunk removal so deletion bursts don't starve
  // reads. When none are configured, GC shares the registered client (gcStorageClients pool below).
  for (auto i = 0u; i < config_.num_gc_storage_clients(); i++) {
    auto gcClient =
        storage::client::StorageClient::create(ClientId::random(fmt::format("{}-gc-{}", appInfo().hostname, i)),
                                               config_.storage_client(),
                                               *mgmtdClient_,
                                               &tpg().bgThreadPool().randomPick());
    XLOGF_IF(FATAL, !gcClient, "Failed to create GC storage client {}!", i);
    gcStorageClients_.push_back(std::move(gcClient));
  }
  auto gcStorageClients = gcStorageClients_.empty() ? std::vector{storageClient_} : gcStorageClients_;

  auto &appInfo = this->appInfo();
  XLOGF_IF(FATAL, !appInfo.nodeId, "Invalid nodeId {}", appInfo.nodeId);
  metaOperator_ = std::make_unique<MetaOperator>(
      config_.meta(),
      appInfo.nodeId,
      kvEngine_,
      mgmtdClient_,
      storageClient_,
      std::move(gcStorageClients),
      std::make_unique<Forward>(config_.meta().forward(), appInfo.nodeId, *backgroundClient_, mgmtdClient_),
      metaCache_,
      &cacheClient_->readSessions());
  auto metaService =
      std::make_unique<MetaSerdeService>(*metaOperator_, [serviceGroups = appInfo.serviceGroups, mgmtd = mgmtdClient_] {
        return collectRootAccessMetaIps(serviceGroups, mgmtd);
      });
  RETURN_ON_ERROR(metaService->startRootAccess());
  RETURN_ON_ERROR(addSerdeService(std::move(metaService), true));

  // init MetaOperator.
  std::optional<Layout> rootLayout;
  if (useMemKV) {
    rootLayout = Layout::newEmpty(ChainTableId(1), 512 << 10, 1);
  }
  auto result = folly::coro::blockingWait(metaOperator_->init(rootLayout));
  if (UNLIKELY(!result)) {
    XLOGF(ERR, "Init MetaOperator failed with {}", result.error().describe());
    RETURN_ON_ERROR(result);
  }

  metaOperator_->start(tpg().bgThreadPool());

  return Void{};
}

CoTryTask<void> MetaServer::setupCache() {
  const auto &config = config_.meta().meta_cache();
  XLOGF(INFO,
        "Starting meta cache client: {} bytes in {} shards, {} bytes in {} shards for listing pages, cached reads {}",
        config.capacity_bytes(),
        config.shards(),
        config.list_capacity_bytes(),
        config.list_shards(),
        config.enable_read() ? "enabled" : "disabled");

  // Hybrid owns the business databases and a separate safe control database.
  // Direct MemKV injection shares its existing store; a new one would split
  // the lifecycle fences from the business transactions they must protect.
  baseKvEngine_ = kvEngine_;
  kv::IKVEngine *controlEngine = nullptr;
  if (auto *hybrid = dynamic_cast<kv::HybridKvEngine *>(baseKvEngine_.get())) {
    controlEngine = &hybrid->controlEngine();
  } else if (auto *mem = dynamic_cast<kv::MemKVEngine *>(baseKvEngine_.get())) {
    controlEngine = mem;
  } else {
    co_return makeError(StatusCode::kInvalidConfig,
                        "Meta cache control transactions require HybridKvEngine or MemKVEngine");
  }

  cacheDirectoryClient_ = std::make_unique<net::Client>(config_.cache_directory_client(), "CacheDir");
  CO_RETURN_ON_ERROR(cacheDirectoryClient_->start("CacheDir"));

  cacheClient_ = std::make_unique<meta_cache_directory::client::CacheClient>(*controlEngine,
                                                                             *cacheDirectoryClient_,
                                                                             config.client());
  CO_RETURN_ON_ERROR(co_await cacheClient_->start(cacheDirectoryClient_->tpg().bgThreadPool()));

  // The control engine serves only the re-enable floor refresh; audits use
  // the request transactions.
  metaCache_ = std::make_shared<MetaCache>(cacheClient_->validator(), config, controlEngine);
  CO_RETURN_ON_ERROR(startCacheRefresh(cacheDirectoryClient_->tpg().bgThreadPool()));
  XLOGF_IF(
      WARN,
      config.unsafe_skip_validation_for_benchmark(),
      "UNSAFE BENCHMARK: serving local metadata cache hits without Directory validation; stale reads are possible");
  // Every business transaction now registers its write set before committing
  // and drops the local copies of what it wrote once committed.
  kvEngine_ = std::make_shared<CacheAwareKVEngine>(baseKvEngine_, cacheClient_->writer(), *metaCache_);
  co_return Void{};
}

Result<Void> MetaServer::startCacheRefresh(CPUExecutorGroup &executor) {
  const auto &config = config_.meta().meta_cache();
  // The initial call below is outside ConfigBase's update mutex. Serialize
  // it with hot-update callbacks before reading their configuration values,
  // so a delayed initial callback cannot apply an older enable state last.
  cacheConfigGuard_ = config.addCallbackGuard(
      [cache = std::weak_ptr(metaCache_), config = &config, mutex = std::make_shared<std::mutex>()] {
        std::lock_guard lock(*mutex);
        if (auto current = cache.lock()) {
          current->setReadEnabled(config->enable_read());
          current->setFillOptions(config->fill_on_read(), config->fill_on_commit());
          current->setAuditOptions(config->audit_sample_rate(), config->audit_max_concurrency());
          current->setS3Fifo(config->eviction().s3fifo());
        }
      });
  cacheConfigGuard_->callCallback();
  // Config callbacks never wait for FDB or walk the caches. Re-enabling reads
  // leaves them bypassed until this worker publishes a fresh version floor.
  cacheRefreshRunner_ = std::make_unique<BackgroundRunner>(executor);
  if (!cacheRefreshRunner_->start(
          "MetaCacheReadRefresh",
          [cache = metaCache_]() -> CoTask<void> {
            auto result = co_await cache->refreshReadVersion();
            if (!result) {
              XLOGF_EVERY_MS(WARN,
                             5000,
                             "Meta cache reads remain bypassed: version refresh failed: {}",
                             result.error());
            }
          },
          [] { return 1_s; })) {
    return makeError(StatusCode::kInvalidConfig, "meta cache read refresh worker refused to start");
  }
  return Void{};
}

Result<Void> MetaServer::beforeStop() {
  if (metaOperator_) metaOperator_->beforeStop();
  if (mgmtdClient_) {
    folly::coro::blockingWait(mgmtdClient_->stop());
  }
  return Void{};
}

Result<Void> MetaServer::afterStop() {
  cacheConfigGuard_.reset();
  if (cacheRefreshRunner_) {
    folly::coro::blockingWait(cacheRefreshRunner_->stopAll());
    cacheRefreshRunner_.reset();
  }
  if (metaOperator_) metaOperator_->afterStop();
  // All writers are drained with the operator; the cache may stop last.
  if (cacheClient_) {
    folly::coro::blockingWait(cacheClient_->stop());
    // Keep borrowed Writer/Validator references valid until their owners are destroyed.
  }
  if (metaCache_ && abandonCacheOnStop_.load(std::memory_order_relaxed)) {
    // Intentionally leaked: the process exits right after stopping.
    new std::shared_ptr<MetaCache>(metaCache_);
    XLOGF(INFO,
          "Abandoned meta cache on stop: {} bytes, {} bytes for listing pages",
          metaCache_->bytes(),
          metaCache_->listBytes());
  }
  if (cacheDirectoryClient_) {
    cacheDirectoryClient_->stopAndJoin();
  }
  for (auto &gcClient : gcStorageClients_) {
    if (gcClient) {
      gcClient->stop();
    }
  }
  if (storageClient_) {
    storageClient_->stop();
  }
  if (backgroundClient_) {
    backgroundClient_->stopAndJoin();
  }
  return Void{};
}

Result<Void> MetaServer::start(const flat::AppInfo &info, std::shared_ptr<kv::IKVEngine> kvEngine) {
  kvEngine_ = std::move(kvEngine);
  return start(info);
}

Result<Void> MetaServer::start(const flat::AppInfo &info,
                               std::unique_ptr<net::Client> client,
                               std::shared_ptr<::hf3fs::client::MgmtdClient> mgmtdClient) {
  backgroundClient_ = std::move(client);
  mgmtdClient_ = std::make_shared<::hf3fs::client::MgmtdClientForServer>(std::move(mgmtdClient));
  return start(info);
}
}  // namespace hf3fs::meta::server
