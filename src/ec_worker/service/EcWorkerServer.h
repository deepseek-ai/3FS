#pragma once

#include <memory>

#include "EcWorkerConfig.h"
#include "EcWorkerOperator.h"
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

namespace hf3fs::ec_worker::server {

class EcWorkerServer : public net::Server {
 public:
  static constexpr auto kName = "EcWorker";
  static constexpr auto kNodeType = flat::NodeType::EC_WORKER;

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
  using Launcher = core::ServerLauncher<EcWorkerServer>;

  struct Config : public ConfigBase<Config> {
    CONFIG_OBJ(base, net::Server::Config, [](net::Server::Config &c) {
      c.set_groups_length(2);
      c.groups(0).listener().set_listen_port(8020);
      c.groups(0).set_services({"EcWorkerSerde"});

      c.groups(1).set_network_type(net::Address::TCP);
      c.groups(1).listener().set_listen_port(9020);
      c.groups(1).set_use_independent_thread_pool(true);
      c.groups(1).set_services({"Core"});
    });
    CONFIG_OBJ(service, EcWorkerConfig, [](EcWorkerConfig &c) {
      c.mgmtd_client().set_enable_auto_refresh(true);
      c.mgmtd_client().set_enable_auto_heartbeat(true);
      c.mgmtd_client().set_enable_auto_extend_client_session(false);
    });
  };

  EcWorkerServer(const Config &config);
  ~EcWorkerServer() override;

  Result<Void> beforeStart() final;
  Result<Void> beforeStop() final;
  Result<Void> afterStop() final;

  std::shared_ptr<::hf3fs::client::MgmtdClient> getMgmtdClient() { return mgmtdClient_; }
  std::shared_ptr<::hf3fs::client::MgmtdClientForServer> getMgmtdClientForServer() { return mgmtdClientForServer_; }
  std::shared_ptr<storage::client::StorageClient> getStorageClient() { return storageClient_; }

 private:
  const Config &config_;

  std::unique_ptr<net::Client> backgroundClient_;
  std::shared_ptr<::hf3fs::client::MgmtdClient> mgmtdClient_;
  std::shared_ptr<::hf3fs::client::MgmtdClientForServer> mgmtdClientForServer_;
  std::shared_ptr<storage::client::StorageClient> storageClient_;
  std::shared_ptr<core::NewCoreService> coreService_;

  [[maybe_unused]] std::unique_ptr<EcWorkerOperator> operator_;
};

}  // namespace hf3fs::ec_worker::server
