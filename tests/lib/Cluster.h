#pragma once

#include <csignal>
#include <folly/FileUtil.h>
#include <folly/Range.h>
#include <folly/Subprocess.h>
#include <folly/experimental/TestUtil.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include "client/fs/Client.h"
#include "common/app/TwoPhaseApplication.h"
#include "common/serde/Serde.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Path.h"
#include "common/utils/Result.h"
#include "ec_worker/service/EcWorkerServer.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fdb/FDBContext.h"
#include "fdb/FDBKVEngine.h"
#include "gc_worker/service/GcWorkerServer.h"
#include "meta/service/MetaServer.h"
#include "meta_cache_directory/server/MetaCacheDirectoryServer.h"
#include "mgmtd/MgmtdServer.h"
#include "storage/service/StorageServer.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::testing {

const std::string kFDBToken = "AACrRaoN8QDNZwFR2wDviSOi";
const flat::ChainTableId kChainTableId = flat::ChainTableId{1};

// a foundationdb app.
class FDBApp {
 public:
  FDBApp() = default;
  ~FDBApp();  // stop fdb process if started.

  // Start FDB and init the root path & user. Port 0 selects a free loopback port.
  Result<Void> start(const Path &path, uint16_t port = 0);

  // init node config.
  Result<Void> init_node_config(flat::NodeType node_type, std::string_view node_config);

 private:
  // start a background fdb process.
  Result<Void> start_fdb(const Path &path, uint16_t port);

 private:
  SERDE_CLASS_FIELD(cluster_file, Path{});
  SERDE_CLASS_FIELD(token, kFDBToken);
  std::shared_ptr<kv::fdb::FDBContext> fdb_context_;
  std::unique_ptr<kv::FDBKVEngine> kv_engine_;
  std::optional<folly::Subprocess> fdbProcess_;
};

template <class T>
class App {
 public:
  Result<Void> wait_start(std::string appCfg,
                          std::string launcherCfg,
                          std::string logFile,
                          int seconds,
                          bool subprocess = true) {
    if (subprocess) {
      return wait_start_subprocess(appCfg, launcherCfg, logFile, seconds);
    } else {
      return wait_start_thread(appCfg, launcherCfg, seconds);
    }
  }

  Result<Void> wait_start_subprocess(std::string appCfg, std::string launcherCfg, std::string logFile, int seconds) {
    auto opts = folly::Subprocess::Options();
    opts.parentDeathSignal(SIGKILL);
    opts.killChildOnDestruction();

    folly::test::TemporaryFile temp_file;
    std::filesystem::path exe_path = std::filesystem::canonical("/proc/self/exe");
    std::vector<std::string> args;
    args.push_back(exe_path.native());
    args.push_back("start_service");
    args.push_back(std::string(nameof::nameof_short_type<T>()));
    args.push_back(temp_file.path().native());
    args.push_back(appCfg);
    args.push_back(launcherCfg);
    args.push_back(logFile);
    subprocess_ = folly::Subprocess(args, opts);

    for (auto i = 0; i < seconds * 10; ++i) {
      auto status = subprocess_->poll();
      if (!status.running()) {
        return makeError(
            StatusCode::kInvalidArg,
            fmt::format("app {} stopped before initialization: {}", nameof::nameof_short_type<T>(), status.str()));
      }
      if (access(temp_file.path().c_str(), R_OK) != 0) {
        // The child writes its bound addresses before unlinking the readiness file.
        // Our open descriptor keeps the contents available after the unlink.
        std::string info;
        if (!folly::readFile(temp_file.fd(), info)) {
          return makeError(StatusCode::kInvalidArg,
                           fmt::format("read app {} info failed!", nameof::nameof_short_type<T>()));
        }
        RETURN_ON_ERROR(serde::fromJsonString(appInfo_, info));
        return Void{};
      }
      std::this_thread::sleep_for(100_ms);
    }
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("wait app {} start timeout after {}s; log: {}.log",
                                 nameof::nameof_short_type<T>(),
                                 seconds,
                                 logFile));
  }

  Result<Void> wait_start_thread(std::string appCfg, std::string launcherCfg, int seconds) {
    FLAGS_in_unittest_env = true;
    FLAGS_app_cfg = appCfg;
    FLAGS_launcher_cfg = launcherCfg;
    thread_ = std::thread([this] {
      char *argv[] = {nullptr};
      XLOGF(INFO, "app {} is running...", nameof::nameof_short_type<T>());
      int ret = app_.run(1, argv);
      XLOGF_IF(ERR, ret != 0, "app {} exit with {}", nameof::nameof_short_type<T>(), ret);
      stopped_ = true;
    });

    for (auto i = 0; i < seconds * 10; ++i) {
      if (stopped_) {
        return makeError(StatusCode::kInvalidArg, fmt::format("app {} is stopped!", nameof::nameof_short_type<T>()));
      }
      if (app_.initialized()) {
        appInfo_ = *app_.info();
        return Void{};
      }
      std::this_thread::sleep_for(100_ms);
    }
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("wait app {} start timeout after {}s", nameof::nameof_short_type<T>(), seconds));
  }

  void stop_and_join() {
    if (subprocess_) {
      if (subprocess_->returnCode().running()) {
        subprocess_->terminateOrKill(30_s);
      }
      subprocess_ = std::nullopt;
    }
    if (thread_ && thread_->joinable()) {
      app_.stop_app();
      thread_->join();
    }
  }

  ~App() { stop_and_join(); }

  const flat::FbsAppInfo &appInfo() const { return appInfo_; }

 private:
  flat::FbsAppInfo appInfo_;
  // use subprocess
  std::optional<folly::Subprocess> subprocess_;
  // use thread
  TwoPhaseApplication<T> app_;
  std::optional<std::thread> thread_;
  std::atomic<bool> stopped_;
};

struct ClusterConfig : public ConfigBase<ClusterConfig> {
  CONFIG_ITEM(num_storage_servers, 2U);
  CONFIG_ITEM(num_disks_per_server, 1U);
  CONFIG_ITEM(enable_ec, false);
  // ec_worker backup disks: all disks of the first num_ec_backup_nodes storage nodes
  CONFIG_ITEM(num_ec_backup_nodes, 1U);
  CONFIG_ITEM(enable_gc, false);
  CONFIG_ITEM(disable_meta, false);
  // One meta cache directory node serving every shard through a single table,
  // with cached reads switched on in meta.
  CONFIG_ITEM(enable_meta_cache, false);
  // Optional receiver for metrics from the real Meta subprocess.
  CONFIG_ITEM(meta_monitor_collector, String{});
};

// a 3FS cluster in a single process.
// Include:
// 1. foundationdb
// 2. mgmtd
// 3. meta
// 4. storage
// 5. fs client
class Cluster {
 public:
  Cluster(const ClusterConfig &config, const client::fs::Client::Config &fsClientConfig = client::fs::Client::Config{});
  ~Cluster() { stop(); }

  Result<Void> start();
  void stop();

  Result<Void> createTargetsAndChainTable(flat::ChainTableId chainTableId = kChainTableId,
                                          uint32_t numTargetsPerDisk = 1U,
                                          uint32_t numTargetsPerChain = 2U,
                                          std::pair<int32_t, int32_t> nodeRange = {-1, -1});
  Result<Void> createCrEcMapping(flat::ChainTableId crChainTableId,
                                 flat::ChainTableId ecChainTableId,
                                 uint32_t crGroupSize,
                                 uint32_t dataFragments,
                                 uint32_t parityFragments);

  std::unique_ptr<client::fs::Client> createFsClient() {
    auto client = std::make_unique<client::fs::Client>(fsClientConfig_);
    if (client->start()) return client;
    return nullptr;
  }

  const auto &nodeIds() { return nodeIds_; }
  const auto &targetIds() { return targetIds_; }
  const auto &mgmtdAddress() const { return mgmtd_addr_; }
  const Path &fdbClusterFile() const { return fdb_.cluster_file(); }
  // Gracefully retires the directory node; meta must keep serving from FDB.
  void stopMetaCacheDirectory() {
    if (metaCacheDirectory_) {
      metaCacheDirectory_->stop_and_join();
      metaCacheDirectory_.reset();
    }
  }
  static constexpr std::string_view clusterId() { return "ci_test"; }
  const auto &nodeTargets(flat::NodeId nodeId) { return nodeTargets_[nodeId]; }
  const auto &chainIds(flat::ChainTableId chainTableId = kChainTableId) { return chainIds_[chainTableId]; }
  const auto &chainNodes(flat::ChainId chainId) { return chainNodes_[chainId]; }

  std::shared_ptr<hf3fs::flat::RoutingInfo> getRoutingInfo();

  bool waitStorageNodeStatus(const std::vector<flat::NodeId> &nodeIds,
                             flat::NodeStatus status = flat::NodeStatus::HEARTBEAT_CONNECTED,
                             size_t maxRetries = 200);
  bool waitStorageTargetStatus(const std::vector<flat::TargetId> &targetIds,
                               flat::LocalTargetState localStatus = flat::LocalTargetState::UPTODATE,
                               flat::PublicTargetState publicStatus = flat::PublicTargetState::SERVING,
                               size_t maxRetries = 200);
  bool waitStorageChainStatus(const std::vector<flat::ChainId> &chainIds, size_t maxRetries = 200);

  Result<flat::NodeId> restartStorage(size_t index);

  Result<flat::NodeId> stopStorage(size_t index);

  Result<Void> restartEcWorkers();

  Result<Void> restartStorage(flat::NodeId nodeId) {
    for (size_t idx = 0; idx < nodeIds_.size(); idx++) {
      if (nodeId == nodeIds_[idx]) {
        return restartStorage(idx).then([](auto &) { return Void{}; });
      }
    }
    return makeError(StatusCode::kInvalidArg);
  }

  Result<Void> stopStorage(flat::NodeId nodeId) {
    for (size_t idx = 0; idx < nodeIds_.size(); idx++) {
      if (nodeId == nodeIds_[idx]) {
        return stopStorage(idx).then([](auto &) { return Void{}; });
      }
    }
    return makeError(StatusCode::kInvalidArg);
  }

 private:
  auto &path() { return tmp_path_.path(); }

  auto &log_path() { return tmp_log_path_.path(); }

  Result<Void> prepareMgmtdConfig();
  Result<Void> prepareNodeConfig(net::Address mgmtd_addr);

 private:
  folly::test::TemporaryDirectory tmp_path_;
  folly::test::TemporaryDirectory tmp_log_path_;
  FDBApp fdb_;

  SERDE_CLASS_FIELD(mgmtd_addr, net::Address{});
  SERDE_CLASS_FIELD(mgmtd_app_config_path, Path{});
  SERDE_CLASS_FIELD(mgmtd_launcher_config_path, Path{});
  SERDE_CLASS_FIELD(meta_app_config_path, Path{});
  SERDE_CLASS_FIELD(storage_app_config_path, std::vector<Path>{});
  SERDE_CLASS_FIELD(ec_worker_app_config_path, std::vector<Path>{});
  SERDE_CLASS_FIELD(gc_worker_app_config_path, std::vector<Path>{});
  SERDE_CLASS_FIELD(meta_cache_directory_app_config_path, Path{});
  SERDE_CLASS_FIELD(general_launcher_config_path, Path{});

  App<mgmtd::MgmtdServer> mgmtd_;
  App<meta::server::MetaServer> meta_;
  std::vector<std::unique_ptr<App<storage::StorageServer>>> storages_;
  std::vector<std::unique_ptr<App<ec_worker::server::EcWorkerServer>>> ecWorkers_;
  std::vector<std::unique_ptr<App<gc_worker::server::GcWorkerServer>>> gcWorkers_;
  std::unique_ptr<App<meta_cache_directory::server::MetaCacheDirectoryServer>> metaCacheDirectory_;

  client::fs::Client::Config fsClientConfig_;
  std::unique_ptr<client::fs::Client> fsClient_;

  const ClusterConfig &cfg_;
  const uint32_t firstChainId_ = 1000;
  const uint32_t firstStorageNodeId_ = 100;
  const uint32_t firstEcWorkerNodeId_ = 10100;
  const uint32_t firstGcWorkerNodeId_ = 20100;
  const uint32_t metaCacheDirectoryNodeId_ = 30100;
  uint32_t currentNumChains_ = 0;
  uint32_t currentNumTargets_ = 0;
  std::vector<flat::NodeId> nodeIds_;
  std::vector<flat::TargetId> targetIds_;
  std::map<flat::ChainTableId, std::vector<flat::ChainId>> chainIds_;
  std::map<flat::NodeId, std::vector<flat::TargetId>> nodeTargets_;
  std::map<flat::ChainId, std::vector<flat::NodeId>> chainNodes_;
};

}  // namespace hf3fs::testing
