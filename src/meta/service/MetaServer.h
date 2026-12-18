#pragma once

#include <atomic>
#include <memory>

#include "client/mgmtd/MgmtdClientForServer.h"
#include "client/storage/StorageClient.h"
#include "common/logging/LogConfig.h"
#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/ConfigBase.h"
#include "core/app/ServerAppConfig.h"
#include "core/app/ServerLauncher.h"
#include "core/app/ServerLauncherConfig.h"
#include "core/app/ServerMgmtdClientFetcher.h"
#include "core/new_service/NewCoreService.h"
#include "fdb/HybridKvEngineConfig.h"
#include "meta/base/Config.h"
#include "meta/components/MetaCache.h"
#include "meta/service/MetaOperator.h"
#include "meta_cache_directory/client/CacheClient.h"

namespace hf3fs::meta::server {

class MetaServer : public net::Server {
 public:
  static constexpr auto kName = "Meta";
  static constexpr auto kNodeType = flat::NodeType::META;

  struct CommonConfig : public ApplicationBase::Config {
    CommonConfig() {
      using logging::LogConfig;
      log().set_categories({LogConfig::makeRootCategoryConfig(), LogConfig::makeEventCategoryConfig()});
      log().set_handlers({LogConfig::makeNormalHandlerConfig(),
                          LogConfig::makeErrHandlerConfig(),
                          LogConfig::makeFatalHandlerConfig(),
                          LogConfig::makeEventHandlerConfig()});
    }
  };

  using AppConfig = core::ServerAppConfig;
  struct LauncherConfig : public core::ServerLauncherConfig {
    LauncherConfig() { mgmtd_client() = hf3fs::client::MgmtdClientForServer::Config{}; }
  };
  using RemoteConfigFetcher = core::launcher::ServerMgmtdClientFetcher;
  using Launcher = core::ServerLauncher<MetaServer>;

  struct Config : public ConfigBase<Config> {
    CONFIG_ITEM(use_memkv, false);

    CONFIG_OBJ(base, net::Server::Config, [](net::Server::Config &c) {
      c.set_groups_length(2);
      c.groups(0).listener().set_listen_port(8000);
      c.groups(0).set_services({"MetaSerde"});

      c.groups(1).set_network_type(net::Address::TCP);
      c.groups(1).listener().set_listen_port(9000);
      c.groups(1).set_use_independent_thread_pool(true);
      c.groups(1).set_services({"Core"});
    });
    // Reduce GRV latency by skipping the log-system liveness check. Under simultaneous faults and clock
    // anomalies, reads may observe an older committed version. Set false to require strict causal reads.
    CONFIG_OBJ(fdb, kv::fdb::FDBConfig, [](kv::fdb::FDBConfig &cfg) { cfg.set_casual_read_risky(true); });
    CONFIG_OBJ(meta, meta::server::Config);
    CONFIG_OBJ(background_client, net::Client::Config);
    // Dedicated Directory RPC/RDMA resources and background cache protocol work.
    CONFIG_OBJ(cache_directory_client, net::Client::Config, [](net::Client::Config &cfg) {
      cfg.processor().set_unpack_msg_in_current_thread(true);
      // Keep client-side RDMA socket IO on the IO workers.
      cfg.io_worker().set_read_write_rdma_in_event_thread(false);
      cfg.io_worker().set_num_event_loop(4);
      // Bound failed cache QPs independently of the longer registration/probe RPC budget.
      cfg.io_worker().ibsocket().set_retry_cnt(2);
      // Directory reads are timed by meta_cache.validate_latency; skip the per-read RDMA distributions.
      cfg.io_worker().ibsocket().set_record_rdma_latency(false);
      cfg.io_worker().transport_pool().set_max_connections(16);
      cfg.thread_pool().set_num_io_threads(4);
      cfg.thread_pool().set_num_proc_threads(2);
    });
    CONFIG_OBJ(mgmtd_client, ::hf3fs::client::MgmtdClientForServer::Config);
    CONFIG_OBJ(storage_client, storage::client::StorageClient::Config, [](storage::client::StorageClient::Config &cfg) {
      cfg.retry().set_init_wait_time(2_s);
      cfg.retry().set_max_wait_time(5_s);
      cfg.retry().set_max_retry_time(5_s);
      cfg.retry().set_max_failures_before_failover(1);
    });
    // Number of extra StorageClient instances dedicated to GC chunk removal (all built from the same
    // storage_client config). When > 0, GC round-robins chunk deletions across these clients while the
    // registered client keeps serving reads (sync/length queries, statFs, chain allocation), so deletion
    // bursts no longer starve reads of network resources. When 0 (default), GC shares the single
    // registered client and there is no behavior change.
    CONFIG_ITEM(num_gc_storage_clients, 0u);
    // Keep the same causal-read policy for either FDB configuration source.
    CONFIG_OBJ(kv_engine, kv::HybridKvEngineConfig, [](kv::HybridKvEngineConfig &cfg) {
      cfg.fdb().set_casual_read_risky(true);
    });
  };

  MetaServer(const Config &config);
  ~MetaServer() override;

  Result<Void> start(const flat::AppInfo &info = {});
  // Injection supports HybridKvEngine or MemKVEngine so control reads cannot
  // silently inherit an unknown database's risky read-version policy.
  Result<Void> start(const flat::AppInfo &info, std::shared_ptr<kv::IKVEngine> kvEngine);
  Result<Void> start(const flat::AppInfo &info,
                     std::unique_ptr<net::Client> client,
                     std::shared_ptr<::hf3fs::client::MgmtdClient> mgmtdClient);

  // set up meta server.
  Result<Void> beforeStart() final;

  // tear down meta server.
  Result<Void> beforeStop() final;
  Result<Void> afterStop() final;

  // For the exiting production process only: stopping leaks the retained
  // metadata cache to the OS instead of freeing a full cache entry by entry,
  // which takes minutes. Tests and embedded servers keep the ordinary release.
  static void abandonCacheOnStop() { abandonCacheOnStop_.store(true, std::memory_order_relaxed); }

 private:
  friend class MetaServerTestHelper;
  friend class MetaCacheConfigTestHelper;
  // Binds control work to Hybrid's safe control engine (or the same injected
  // MemKV store), then wraps the business engine to register its write sets.
  CoTryTask<void> setupCache();
  Result<Void> startCacheRefresh(CPUExecutorGroup &executor);

  static inline std::atomic<bool> abandonCacheOnStop_{false};

  const Config &config_;

  // afterStop stops workers without destroying borrowed dependencies. Reverse
  // member destruction releases the cache-aware engine and MetaCache before
  // CacheClient, then its network client and independently owned base engine,
  // which also owns the safe control database when using Hybrid/FDB.
  std::shared_ptr<kv::IKVEngine> baseKvEngine_;
  std::unique_ptr<net::Client> cacheDirectoryClient_;
  std::unique_ptr<meta_cache_directory::client::CacheClient> cacheClient_;
  std::shared_ptr<MetaCache> metaCache_;
  std::unique_ptr<BackgroundRunner> cacheRefreshRunner_;
  std::unique_ptr<ConfigCallbackGuard> cacheConfigGuard_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;
  std::unique_ptr<net::Client> backgroundClient_;
  std::shared_ptr<::hf3fs::client::MgmtdClientForServer> mgmtdClient_;
  std::shared_ptr<::hf3fs::storage::client::StorageClient> storageClient_;
  // Extra clients dedicated to GC chunk removal (Config::num_gc_storage_clients). Empty by default.
  std::vector<std::shared_ptr<::hf3fs::storage::client::StorageClient>> gcStorageClients_;
  std::unique_ptr<MetaOperator> metaOperator_;
  std::shared_ptr<core::NewCoreService> coreService_;
};

}  // namespace hf3fs::meta::server
