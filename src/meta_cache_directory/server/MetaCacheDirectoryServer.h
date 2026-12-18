#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "FdbHealth.h"
#include "MetaCacheDirectoryConfig.h"
#include "MetaCacheDirectoryService.h"
#include "ShardLifecycle.h"
#include "common/app/ApplicationBase.h"
#include "common/net/Server.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "core/app/ServerAppConfig.h"
#include "core/app/ServerLauncher.h"
#include "core/app/ServerLauncherConfig.h"
#include "core/app/ServerMgmtdClientFetcher.h"
#include "core/new_service/NewCoreService.h"
#include "fdb/HybridKvEngine.h"

namespace hf3fs::meta_cache_directory::server {

// Hosts the directory shards assigned to this node. Every shard has its own
// control record and lifecycle state machine (ShardLifecycle) over an RDMA
// table (DirectoryShard). The RPC service listens before any shard is
// installed. Planned shutdown asks each lifecycle to retire, joins its loop and
// registration cleanup, then drains sockets before releasing the MRs. Unconfirmed retirement keeps
// resources alive; forced termination is a crash.
class MetaCacheDirectoryServer : public net::Server {
 public:
  static constexpr auto kName = "MetaCacheDirectory";
  static constexpr auto kNodeType = flat::NodeType::META_CACHE_DIRECTORY;

  using CommonConfig = ApplicationBase::Config;
  using AppConfig = core::ServerAppConfig;
  struct LauncherConfig : core::ServerLauncherConfig {
    LauncherConfig() { mgmtd_client() = hf3fs::client::MgmtdClientForServer::Config{}; }
  };

  using RemoteConfigFetcher = core::launcher::ServerMgmtdClientFetcher;
  using Launcher = core::ServerLauncher<MetaCacheDirectoryServer>;

  struct Config : ConfigBase<Config> {
    CONFIG_OBJ(base, net::Server::Config, [](net::Server::Config &config) {
      config.thread_pool().set_num_proc_threads(8);
      config.thread_pool().set_num_io_threads(4);
      config.thread_pool().set_num_bg_threads(4);
      config.thread_pool().set_proc_thread_pool_stratetry(CPUExecutorGroup::ExecutorStrategy::GROUP_4_LIFO_THROTTLED);
      config.thread_pool().set_io_thread_pool_stratetry(CPUExecutorGroup::ExecutorStrategy::SHARED_QUEUE);
      config.thread_pool().set_bg_thread_pool_stratetry(CPUExecutorGroup::ExecutorStrategy::SHARED_QUEUE);
      config.set_groups_length(2);
      config.groups(0).io_worker().set_num_event_loop(4);
      config.groups(0).io_worker().set_read_write_rdma_in_event_thread(true);
      config.groups(0).processor().set_unpack_msg_in_current_thread(true);
      config.groups(0).listener().set_listen_port(8040);
      config.groups(0).set_network_type(net::Address::RDMA);
      config.groups(0).set_services({"MetaCacheDirectorySerde"});
      config.groups(1).set_network_type(net::Address::TCP);
      config.groups(1).listener().set_listen_port(9040);
      config.groups(1).set_use_independent_thread_pool(true);
      config.groups(1).set_services({"Core"});
    });
    CONFIG_OBJ(service, MetaCacheDirectoryConfig, [](MetaCacheDirectoryConfig &config) {
      config.mgmtd_client().set_enable_auto_refresh(true);
      config.mgmtd_client().set_enable_auto_heartbeat(true);
      config.mgmtd_client().set_enable_auto_extend_client_session(false);
    });
  };

  explicit MetaCacheDirectoryServer(const Config &config);
  ~MetaCacheDirectoryServer() override;

  Result<Void> beforeStart() override;
  Result<Void> afterStart() override;
  Result<Void> beforeStop() override;
  Result<Void> afterStop() override;

 private:
  const Config &config_;
  std::unique_ptr<net::Client> backgroundClient_;
  std::shared_ptr<hf3fs::client::MgmtdClient> mgmtdClient_;
  std::shared_ptr<core::NewCoreService> coreService_;
  // Owns the safe control database borrowed by control_; afterStop destroys
  // shard lifecycles and ControlStore before releasing this engine.
  std::shared_ptr<kv::HybridKvEngine> kvEngine_;
  std::unique_ptr<ControlStore> control_;
  // One shared timestamp for all shards, independent of their table/state.
  FdbHealth fdbHealth_;
  // One lifecycle per logical shard; several may share one DirectoryShard
  // (one table and registration state machine) when shards_per_table > 1.
  std::vector<std::unique_ptr<ShardLifecycle>> shards_;
  // Read sessions of every owned shard; shared with the RPC service.
  std::shared_ptr<ReadSessionStore> readSessions_;
  // Serves read-session RPCs away from the processor threads; outlives the RPC service.
  std::unique_ptr<DynamicCoroutinesPool> readSessionPool_;
  std::unique_ptr<BackgroundRunner> backgroundRunner_;
};

}  // namespace hf3fs::meta_cache_directory::server
