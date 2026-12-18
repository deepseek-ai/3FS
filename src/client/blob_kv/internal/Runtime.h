#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/internal/IbRuntime.h"
#include "client/blob_kv/maintenance/ServiceConfig.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "common/app/AppInfo.h"
#include "common/monitor/Monitor.h"
#include "common/net/Client.h"
#include "common/utils/BackgroundRunner.h"

namespace hf3fs::blob_kv::internal {

// In-tree runtime shared by the SDK facade and maintenance; never installed.
// Its address is stable because clients and reload callbacks borrow its config.
class Runtime {
 public:
  explicit Runtime(const std::string &configPath);
  ~Runtime();
  Runtime(const Runtime &) = delete;
  Runtime &operator=(const Runtime &) = delete;

  void close();
  Client &client() const;
  const ClientConfig &config() const { return serviceConfig_.blob_kv(); }
  const maintenance::ServiceConfig &maintenanceConfig() const { return serviceConfig_.maintenance(); }
  TableRecord makeTableRecord(const Uuid &id, std::string_view name, uint64_t createdAtUs) const;
  Result<TableConfig> tableConfig(const TableRecord &record) const;

  template <typename T>
  T run(CoTask<T> task) {
    return std::move(task).scheduleOn(&requestExecutor()).start().get();
  }

 private:
  class ClusterConfig : public ConfigBase<ClusterConfig> {
   public:
    CONFIG_ITEM(key_cluster_id, "");
    CONFIG_OBJ(key_mgmtd, hf3fs::client::MgmtdClientForClient::Config);
    CONFIG_ITEM(chunk_cluster_id, "");  // empty/equal uses key_mgmtd
    CONFIG_OBJ(chunk_mgmtd, hf3fs::client::MgmtdClientForClient::Config);
    CONFIG_OBJ(blob_kv, TableConfig);
  };

  class ServiceConfig : public ConfigBase<ServiceConfig> {
   public:
    CONFIG_ITEM(cluster_config, "cluster.toml", [](const auto &path) { return !path.empty(); });
    CONFIG_ITEM(check_config_interval, 60_s, [](Duration interval) { return interval >= 0_s; });
    CONFIG_ITEM(log, "INFO:normal; normal=file:path=blobkv_lib.log,async=true");
    // Create parent directories of file log handlers at startup; false requires them to exist.
    CONFIG_ITEM(create_log_directories, true);
    CONFIG_ITEM(client_name, "blobkv-lib");
    CONFIG_OBJ(monitor, monitor::Monitor::Config);
    CONFIG_OBJ(ib_devices, net::IBDevice::Config);
    CONFIG_OBJ(net_client, net::Client::Config);
    CONFIG_OBJ(blob_kv, ClientConfig);
    CONFIG_OBJ(maintenance, maintenance::ServiceConfig);
    CONFIG_OBJ(key_store, storage::client::StorageClient::Config, [](storage::client::StorageClient::Config &c) {
      c.set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
    });
    CONFIG_OBJ(chunk_store, storage::client::StorageClient::Config, [](storage::client::StorageClient::Config &c) {
      c.set_implementation_type(storage::client::StorageClient::ImplementationType::Blob);
    });

   public:
    void pinMonitorConfig() { startupMonitor_ = monitor().toToml(); }
    Result<Void> overallValidate() const override {
      if (startupMonitor_ && monitor().toToml() != *startupMonitor_) {
        return makeError(StatusCode::kConfigInvalidValue, "Monitor configuration requires restarting the process");
      }
      return Void{};
    }

   private:
    std::optional<toml::table> startupMonitor_;
  };

  Result<Void> loadConfig();
  CoTask<void> tryReloadConfig();
  folly::CPUThreadPoolExecutor &requestExecutor() const;
  std::shared_ptr<hf3fs::client::MgmtdClientForClient> makeMgmtdClient(
      const std::string &clusterId,
      const hf3fs::client::MgmtdClientForClient::Config &config,
      const ClientId &clientId,
      std::string_view storeRole);

  std::optional<IbRuntime> ibRuntime_;
  ServiceConfig serviceConfig_;
  ClusterConfig clusterConfig_;
  const Path configPath_;
  Path clusterConfigPath_;  // Resolved at startup; reload never changes either path.
  std::pair<std::string, std::string> lastConfig_;
  const std::string physicalHostname_;
  const std::string podName_;
  const flat::AppInfo appInfo_;  // Config template inputs.
  const ClientId keyClientId_;
  const ClientId chunkClientId_;
  std::unique_ptr<net::Client> netClient_;
  std::shared_ptr<hf3fs::client::MgmtdClientForClient> keyMgmtd_;
  std::shared_ptr<hf3fs::client::MgmtdClientForClient> chunkMgmtd_;
  std::unique_ptr<Client> client_;
  std::unique_ptr<BackgroundRunner> backgroundRunner_;
  bool closed_ = false;
};

}  // namespace hf3fs::blob_kv::internal
