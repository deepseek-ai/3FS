#include "Cluster.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <gflags/gflags.h>
#include <pwd.h>
#include <queue>
#include <random>
#include <spawn.h>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "common/app/TwoPhaseApplication.h"
#include "common/kv/WithTransaction.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/Address.h"
#include "common/utils/Duration.h"
#include "common/utils/FdWrapper.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/SysResource.h"
#include "common/utils/Uuid.h"
#include "core/user/UserStore.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fdb/FDBRetryStrategy.h"
#include "fmt/core.h"
#include "meta/components/ChainAllocator.h"
#include "meta/store/MetaStore.h"
#include "mgmtd/store/MgmtdStore.h"
#include "storage/service/StorageServer.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/meta/UntrackedTestTransaction.h"

DECLARE_bool(in_unittest_env);
DECLARE_string(app_cfg);
DECLARE_string(launcher_cfg);
DECLARE_string(log_to_directory);

std::optional<int> main_hook(int argc, char *argv[]) {
  if (argc < 2 || std::string(argv[1]) != "start_service") {
    return std::nullopt;
  }
  auto service = std::string(argv[2]);
  auto tmp_file = std::string(argv[3]);
  FLAGS_app_cfg = std::string(argv[4]);
  FLAGS_launcher_cfg = std::string(argv[5]);
  auto logFile = std::string(argv[6]);
  setenv("LOG_FILE", fmt::format("{}.log", logFile).c_str(), 1);
  freopen(fmt::format("{}.stdout", logFile).c_str(), "a", stdout);
  freopen(fmt::format("{}.stderr", logFile).c_str(), "a", stderr);

  auto duration = std::chrono::microseconds(100);
  auto watchThread = [&](auto &app) -> std::jthread {
    return std::jthread([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (app.initialized()) {
          auto info = hf3fs::serde::toJsonString(static_cast<const hf3fs::flat::FbsAppInfo &>(*app.info()));
          if (!folly::writeFile(info, tmp_file.c_str())) {
            XLOGF(FATAL, "write app info to {} failed", tmp_file);
          }
          if (unlink(tmp_file.c_str()) != 0) {
            XLOGF(FATAL, "remove readiness file {} failed", tmp_file);
          }
          break;
        }
        std::this_thread::sleep_for(duration);
      }
    });
  };

  auto name = fmt::format("{}", service);
  char *app_argv[] = {argv[0]};
  prctl(PR_SET_NAME, name.c_str());
  if (service == "StorageServer") {
    auto app = hf3fs::TwoPhaseApplication<hf3fs::storage::StorageServer>();
    auto thread = watchThread(app);
    return app.run(1, app_argv);
  } else if (service == "EcWorkerServer") {
    auto app = hf3fs::TwoPhaseApplication<hf3fs::ec_worker::server::EcWorkerServer>();
    auto thread = watchThread(app);
    return app.run(1, app_argv);
  } else if (service == "GcWorkerServer") {
    auto app = hf3fs::TwoPhaseApplication<hf3fs::gc_worker::server::GcWorkerServer>();
    auto thread = watchThread(app);
    return app.run(1, app_argv);
  } else if (service == "MetaCacheDirectoryServer") {
    auto app = hf3fs::TwoPhaseApplication<hf3fs::meta_cache_directory::server::MetaCacheDirectoryServer>();
    auto thread = watchThread(app);
    return app.run(1, app_argv);
  } else if (service == "MetaServer") {
    auto app = hf3fs::TwoPhaseApplication<hf3fs::meta::server::MetaServer>();
    auto thread = watchThread(app);
    return app.run(1, app_argv);
  } else if (service == "MgmtdServer") {
    auto app = hf3fs::TwoPhaseApplication<hf3fs::mgmtd::MgmtdServer>();
    auto thread = watchThread(app);
    return app.run(1, app_argv);
  } else {
    fmt::println("unknown service {}", service);
    return std::optional(-1);
  }
}

namespace hf3fs::testing {

// Target initialization can wait on filesystem I/O shared by parallel CI tests.
// Apply the same bounded startup budget to new and restarted storage servers.
constexpr int kStorageStartupTimeoutSeconds = 150;

FDBApp::~FDBApp() {
  if (fdbProcess_) {
    if (fdbProcess_->returnCode().running()) {
      fdbProcess_->terminateOrKill(1000_ms);
    }
    fdbProcess_ = std::nullopt;
  }
}

Result<Void> FDBApp::start(const Path &path, uint16_t port) {
  // 1. start fdb process.
  RETURN_AND_LOG_ON_ERROR(start_fdb(path, port));

  kv::fdb::FDBConfig fdb_config;
  fdb_config.set_clusterFile(cluster_file_.string());
  fdb_context_ = kv::fdb::FDBContext::create(fdb_config);
  kv_engine_ = std::make_unique<hf3fs::tests::UntrackedTestFDBKVEngine>(fdb_context_->getDB());

  // 2. create root user.
  {
    XLOGF(INFO, "creating root user ...");
    core::UserStore store;
    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<flat::UserAttr> {
      co_return co_await store.addUser(txn, flat::Uid{0}, "root", {}, true, true, token_);
    };
    auto commitRes = folly::coro::blockingWait(kv::WithTransaction(kv::FDBRetryStrategy({1_s, 10, false}))
                                                   .run(kv_engine_->createReadWriteTransaction(), std::move(handler)));
    RETURN_AND_LOG_ON_ERROR(commitRes);
  }

  // 3. init file system.
  {
    XLOGF(INFO, "initializing filesystem ...");
    auto chunkSize = 512_KB;
    auto stripeSize = 1;
    auto chainAlloc = std::make_unique<meta::server::RoundRobinChainAllocator>(nullptr);
    auto rootLayout = meta::Layout::newEmpty(kChainTableId, chunkSize, stripeSize);
    auto op = meta::server::MetaStore::initFileSystem(*chainAlloc, rootLayout);

    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> { co_return co_await op->run(txn); };
    auto commitRes = folly::coro::blockingWait(kv::WithTransaction(kv::FDBRetryStrategy({1_s, 10, false}))
                                                   .run(kv_engine_->createReadWriteTransaction(), std::move(handler)));
    RETURN_AND_LOG_ON_ERROR(commitRes);
  }

  return Void{};
}

Result<Void> FDBApp::init_node_config(flat::NodeType node_type, std::string_view node_config) {
  auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<flat::ConfigVersion> {
    mgmtd::MgmtdStore store{};
    auto configInfo = co_await store.loadLatestConfig(txn, node_type);
    CO_RETURN_ON_ERROR(configInfo);
    flat::ConfigVersion ver{1};
    auto writeRes = co_await store.storeConfig(txn, node_type, flat::ConfigInfo::create(ver, std::string{node_config}));
    CO_RETURN_ON_ERROR(writeRes);
    co_return ver;
  };

  auto commitRes = folly::coro::blockingWait(kv::WithTransaction(kv::FDBRetryStrategy({1_s, 10, false}))
                                                 .run(kv_engine_->createReadWriteTransaction(), std::move(handler)));
  RETURN_AND_LOG_ON_ERROR(commitRes);
  return Void{};
}

Result<Void> FDBApp::start_fdb(const Path &path, uint16_t port) {
  if (fdbProcess_) {
    return makeError(StatusCode::kInvalidArg, "already started!");
  }

  // Prefer the configured FoundationDB bin directory, then fall back to PATH.
  // SysResource::exec returns success with empty output when `which` finds no match.
  auto findBinary = [](const std::string &name) -> Result<std::string> {
#ifdef HF3FS_FDB_BIN_DIR
    auto inBinDir = fmt::format("{}/{}", HF3FS_FDB_BIN_DIR, name);
    if (std::filesystem::exists(inBinDir)) {
      return inBinDir;
    }
#endif
    auto res = SysResource::exec(fmt::format("which {}", name));
    RETURN_AND_LOG_ON_ERROR(res);
    if (!res->empty()) {
      res->pop_back();  // strip trailing '\n'
    }
    if (res->empty()) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("cannot locate '{}' in the configured FoundationDB bin directory or PATH", name));
    }
    return std::move(*res);
  };

  CHECK_RESULT(fdbserver, findBinary("fdbserver"));
  CHECK_RESULT(fdbcli, findBinary("fdbcli"));
  CHECK_RESULT(timeout, findBinary("timeout"));
  XLOGF(INFO, "fdb use server {} client {}", fdbserver, fdbcli);

  boost::system::error_code ec{};
  boost::filesystem::create_directories(path, ec);
  if (ec.failed()) {
    return makeError(StatusCode::kInvalidArg, fmt::format("create directory {} failed: {}", path, ec.message()));
  }

  cluster_file_ = path / "fdb.cluster";
  auto startAttempt = [&](int attempt) -> Result<Void> {
    auto listenPort = port;
    FdWrapper reservation;
    if (listenPort == 0) {
      // FDB listens on loopback. A port allocated on an RDMA interface may
      // already be in use on loopback by another parallel test.
      reservation = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (!reservation.valid()) {
        return makeError(StatusCode::kInvalidArg, fmt::format("create FDB port reservation failed: {}", errno));
      }
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      if (::bind(reservation, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        return makeError(StatusCode::kInvalidArg, fmt::format("bind FDB port reservation failed: {}", errno));
      }
      socklen_t addressLength = sizeof(address);
      if (::getsockname(reservation, reinterpret_cast<sockaddr *>(&address), &addressLength) != 0) {
        return makeError(StatusCode::kInvalidArg, fmt::format("get FDB reserved port failed: {}", errno));
      }
      listenPort = ntohs(address.sin_port);
    }

    // Never identify a database by its port: even a brief port handoff race
    // must not let fdbcli or our clients access another test's database.
    auto clusterId = Uuid::random().toHexString();
    std::erase(clusterId, '-');
    std::ofstream clusterFile{cluster_file_};
    clusterFile << fmt::format("test:{}@127.0.0.1:{}", clusterId, listenPort);
    clusterFile.close();
    if (!clusterFile) {
      return makeError(StatusCode::kInvalidArg, fmt::format("write fdb cluster {} failed", cluster_file_));
    }

    // A retry must not reuse state left by a partially started server.
    auto dataPath = path / fmt::format("{}-{}", attempt, clusterId);
    boost::filesystem::create_directories(dataPath, ec);
    if (ec.failed()) {
      return makeError(StatusCode::kInvalidArg, fmt::format("create directory {} failed: {}", dataPath, ec.message()));
    }

    auto opts = folly::Subprocess::Options();
    opts.parentDeathSignal(SIGKILL);
    opts.killChildOnDestruction();
    std::vector<std::string> serverArgs{timeout,
                                        "1h",
                                        fdbserver,
                                        "-p",
                                        fmt::format("127.0.0.1:{}", listenPort),
                                        "-d",
                                        dataPath.string(),
                                        "-L",
                                        dataPath.string(),
                                        "-C",
                                        cluster_file_.string()};
    reservation.close();
    fdbProcess_.emplace(serverArgs, opts);
    auto serverStatus = fdbProcess_->waitTimeout(2_s);
    if (!serverStatus.running()) {
      return makeError(
          StatusCode::kInvalidArg,
          fmt::format("fdbserver stopped before configuration on port {}: {}", listenPort, serverStatus.str()));
    }

    // SysResource::exec does not check the command's exit status. Use an argv
    // subprocess and a bounded wait so configuration failures cannot be ignored.
    std::vector<std::string> configureArgs{timeout,
                                           "--kill-after=1s",
                                           "20s",
                                           fdbcli,
                                           "-C",
                                           cluster_file_.string(),
                                           "--exec",
                                           "configure new memory single"};
    folly::Subprocess configure(configureArgs, opts);
    auto configureStatus = configure.wait();
    serverStatus = fdbProcess_->poll();
    if (!serverStatus.running()) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("fdbserver stopped during configuration: {}", serverStatus.str()));
    }
    if (!configureStatus.exited() || configureStatus.exitStatus() != 0) {
      return makeError(StatusCode::kInvalidArg, fmt::format("fdbcli configuration failed: {}", configureStatus.str()));
    }
    return Void{};
  };

  // FDB cannot inherit the reservation socket, so retry the remaining handoff
  // race with a fresh port. Explicit ports are kept for deterministic callers.
  const int maxAttempts = port == 0 ? 5 : 1;
  for (int attempt = 0; attempt < maxAttempts; ++attempt) {
    auto result = startAttempt(attempt);
    if (result) {
      return result;
    }
    if (fdbProcess_) {
      if (fdbProcess_->returnCode().running()) {
        fdbProcess_->terminateOrKill(1000_ms);
      }
      fdbProcess_.reset();
    }
    if (attempt + 1 == maxAttempts) {
      return result;
    }
    XLOGF(WARN, "FDB startup attempt {} failed, retrying: {}", attempt + 1, result.error());
  }
  return makeError(StatusCode::kInvalidArg, "FDB startup attempts exhausted");
}

auto getTmpLogDirectory() {
  auto testInfo = ::testing::UnitTest::GetInstance()->current_test_info();
  auto testName = testInfo ? fmt::format("{}-{}", testInfo->test_suite_name(), testInfo->name()) : "UnknownTest";
  std::replace(testName.begin(), testName.end(), '/', '_');
  auto logDir =
      FLAGS_log_to_directory.empty()
          ? fmt::format("/tmp/test-log-{}/{:%Y-%m-%d}", getpwuid(geteuid())->pw_name, std::chrono::system_clock::now())
          : FLAGS_log_to_directory;
  std::filesystem::create_directories(logDir);
  return folly::test::TemporaryDirectory(testName, logDir, folly::test::TemporaryDirectory::Scope::PERMANENT);
}

Cluster::Cluster(const ClusterConfig &config, const client::fs::Client::Config &fsClientConfig)
    : tmp_log_path_(getTmpLogDirectory()),
      fsClientConfig_(fsClientConfig),
      cfg_(config) {
  // CI runners are shared, and an mgmtd admin RPC such as SetChains persists the
  // chain state to FDB, so a healthy mgmtd can take longer than the 1s RPC
  // default to answer. These clusters run a single mgmtd, where a timed-out admin
  // RPC cannot fail over and surfaces as PrimaryMgmtdNotFound. Match the budget
  // UnitTestFabric uses for its client.
  fsClientConfig_.client().set_default_timeout(5_s);
}

Result<Void> Cluster::start() {
  net::test::SetupIB::SetUpTestSuite();
  new std::vector<net::IBDevice::Ptr>(net::IBDevice::all());  // make exit happy.

  XLOGF(CRITICAL, "start cluster, output server logs to {}", log_path());

  // Start FDB on a free loopback port. Mgmtd binds port 0 independently.
  RETURN_AND_LOG_ON_ERROR(fdb_.start(path() / "fdb"));

  // 3. prepare mgmtd config.
  RETURN_AND_LOG_ON_ERROR(prepareMgmtdConfig());

  // 4. start mgmtd.
  FLAGS_in_unittest_env = true;
  RETURN_AND_LOG_ON_ERROR(mgmtd_.wait_start(mgmtd_app_config_path_.string(),
                                            mgmtd_launcher_config_path_.string(),
                                            fmt::format("{}/mgmtd", log_path()),
                                            8));
  XLOGF(INFO, "### mgmtd started!\n\n\n");

  auto mgmtdAddresses = flat::extractAddresses(mgmtd_.appInfo().serviceGroups, "Mgmtd", net::Address::RDMA, false);
  if (mgmtdAddresses.empty()) {
    return makeError(StatusCode::kInvalidArg, "mgmtd started without an RDMA address");
  }
  mgmtd_addr_ = mgmtdAddresses.front();
  RETURN_AND_LOG_ON_ERROR(prepareNodeConfig(mgmtd_addr_));

  // 5. start meta.
  if (!cfg_.disable_meta()) {
    RETURN_AND_LOG_ON_ERROR(meta_.wait_start(meta_app_config_path_.string(),
                                             general_launcher_config_path_.string(),
                                             fmt::format("{}/meta", log_path()),
                                             8));
    XLOGF(INFO, "### meta started!\n\n\n");
  }

  // Meta registers writes whether or not a directory exists; the directory
  // only has to come up before cached reads are expected.
  if (cfg_.enable_meta_cache()) {
    metaCacheDirectory_ = std::make_unique<App<meta_cache_directory::server::MetaCacheDirectoryServer>>();
    RETURN_AND_LOG_ON_ERROR(metaCacheDirectory_->wait_start(meta_cache_directory_app_config_path_.string(),
                                                            general_launcher_config_path_.string(),
                                                            fmt::format("{}/meta_cache_directory", log_path()),
                                                            30));
    XLOGF(INFO, "### meta cache directory started!\n\n\n");
  }

  // 6. start storage.
  for (uint32_t i = 0; i < cfg_.num_storage_servers(); i++) {
    storages_.push_back(std::make_unique<App<storage::StorageServer>>());
    RETURN_AND_LOG_ON_ERROR(storages_.back()->wait_start(storage_app_config_path_[i].string(),
                                                         general_launcher_config_path_.string(),
                                                         fmt::format("{}/storage-{}", log_path(), i),
                                                         kStorageStartupTimeoutSeconds));
    XLOGF(INFO, "### storage started!\n\n\n");
  }

  if (cfg_.enable_ec()) {
    for (uint32_t i = 0; i < cfg_.num_storage_servers(); i++) {
      ecWorkers_.push_back(std::make_unique<App<ec_worker::server::EcWorkerServer>>());
      RETURN_AND_LOG_ON_ERROR(ecWorkers_.back()->wait_start(ec_worker_app_config_path_[i].string(),
                                                            general_launcher_config_path_.string(),
                                                            fmt::format("{}/ec_worker-{}", log_path(), i),
                                                            30,
                                                            false /** subprocess */));
      XLOGF(INFO, "### ec mgmtd started!\n\n\n");
    }
  }

  if (cfg_.enable_gc()) {
    for (uint32_t i = 0; i < cfg_.num_storage_servers(); i++) {
      gcWorkers_.push_back(std::make_unique<App<gc_worker::server::GcWorkerServer>>());
      RETURN_AND_LOG_ON_ERROR(gcWorkers_.back()->wait_start(gc_worker_app_config_path_[i].string(),
                                                            general_launcher_config_path_.string(),
                                                            fmt::format("{}/gc_worker-{}", log_path(), i),
                                                            30,
                                                            false /** subprocess */));
      XLOGF(INFO, "### gc_worker started!\n\n\n");
    }
  }

  fsClientConfig_.set_cluster_id("ci_test");
  fsClientConfig_.user_info().set_uid(flat::Uid{0});
  fsClientConfig_.user_info().set_gid(flat::Gid{0});
  fsClientConfig_.user_info().set_gids({});
  fsClientConfig_.user_info().set_token(kFDBToken);

  fsClientConfig_.mgmtd().set_mgmtd_server_addresses({mgmtd_addr_});
  fsClientConfig_.mgmtd().set_enable_auto_refresh(true);
  fsClientConfig_.mgmtd().set_enable_auto_heartbeat(false);
  fsClientConfig_.mgmtd().set_auto_refresh_interval(500_ms);
  fsClientConfig_.mgmtd().set_accept_incomplete_routing_info_during_mgmtd_bootstrapping(true);

  auto &storageClientConfig = fsClientConfig_.storage();
  storageClientConfig.set_warmup_connections_on_startup(true);
  storageClientConfig.set_create_net_client_for_updates(true);
  storageClientConfig.set_offload_checksum_computation(true);
  storageClientConfig.net_client_for_updates() = storageClientConfig.net_client();
  storageClientConfig.retry().set_init_wait_time(3_s);
  storageClientConfig.retry().set_max_wait_time(10_s);
  storageClientConfig.retry().set_max_retry_time(200_s);
  storageClientConfig.set_max_inline_read_bytes(4_KB);
  storageClientConfig.set_max_inline_write_bytes(4_KB);
  storageClientConfig.traffic_control().set_reallocate_channel(true);

  if (cfg_.enable_ec()) {
    storageClientConfig.set_implementation_type(storage::client::StorageClient::ImplementationType::Blob);
  }

  fsClient_ = createFsClient();

  return Void{};
}

void Cluster::stop() {
  if (fsClient_) {
    fsClient_->stop();
    fsClient_.reset();
  }
  for (auto &gcWorker : gcWorkers_) {
    gcWorker->stop_and_join();
  }
  gcWorkers_.clear();
  for (auto &ecWorker : ecWorkers_) {
    ecWorker->stop_and_join();
  }
  ecWorkers_.clear();
  // Retires its shards in FDB while meta is still up to observe BYPASS.
  stopMetaCacheDirectory();
  meta_.stop_and_join();
  for (auto &storage : storages_) {
    storage->stop_and_join();
  }
  storages_.clear();
  mgmtd_.stop_and_join();
}

Result<Void> Cluster::createTargetsAndChainTable(flat::ChainTableId chainTableId,
                                                 uint32_t numTargetsPerDisk,
                                                 uint32_t numTargetsPerChain,
                                                 std::pair<int32_t, int32_t> nodeRange) {
  std::map<uint32_t, std::deque<std::pair<uint32_t, flat::TargetId>>> nodeUnusedTargets;

  uint32_t nodeBegin = nodeRange.first != -1 ? nodeRange.first : 0;
  uint32_t nodeEnd = nodeRange.second != -1 ? nodeRange.second : cfg_.num_storage_servers();
  if (nodeBegin > nodeEnd || nodeEnd > cfg_.num_storage_servers()) {
    XLOGF(ERR, "Invalid node range {} {}", nodeBegin, nodeEnd);
    return makeError(StatusCode::kInvalidArg);
  }
  for (uint32_t nodeIdx = nodeBegin; nodeIdx < nodeEnd; nodeIdx++) {
    auto nodeId = nodeIds_[nodeIdx];
    for (uint32_t diskIdx = 0; diskIdx < cfg_.num_disks_per_server(); diskIdx++) {
      for (uint32_t targetIdx = 0; targetIdx < numTargetsPerDisk; targetIdx++, currentNumTargets_++) {
        uint64_t targetId =
            ((uint64_t)nodeId * 1000000 * chainTableId) + diskIdx * numTargetsPerDisk + currentNumTargets_;
        targetIds_.push_back(flat::TargetId(targetId));
        nodeTargets_[nodeId].push_back(flat::TargetId(targetId));
        nodeUnusedTargets[nodeIdx].push_back({diskIdx, flat::TargetId(targetId)});
        XLOGF(INFO, "add an unused target {} on disk {} of node {}", targetId, diskIdx, nodeId);
      }
    }
  }

  uint32_t numTargets = (nodeEnd - nodeBegin) * cfg_.num_disks_per_server() * numTargetsPerDisk;
  uint32_t numChains = numTargets / numTargetsPerChain;
  XLOGF(INFO, "creating chain table {} with {} targets and {} chains", chainTableId, numTargets, numChains);

  std::vector<flat::ChainSetting> chainSettings;
  auto admin = fsClient_->client_for_admin();

  for (uint32_t chainIdx = 0, usedTargets = 0; chainIdx < numChains; chainIdx++, currentNumChains_++) {
    flat::ChainSetting chain;
    chain.chainId = flat::ChainId(firstChainId_ + currentNumChains_);
    chainIds_[chainTableId].push_back(chain.chainId);
    XLOGF(INFO, "building chain {} on table {}", chain.chainId, chainTableId);

    std::vector<CoTryTask<Void>> createTargetReqs;

    for (uint64_t targetIdx = 0; targetIdx < numTargetsPerChain; targetIdx++, usedTargets++) {
      auto nodeIdx = nodeBegin + (usedTargets % (nodeEnd - nodeBegin));
      auto nodeId = nodeIds_[nodeIdx];
      chainNodes_[chain.chainId].push_back(nodeId);

      auto &unusedTargets = nodeUnusedTargets[nodeIdx];

      if (unusedTargets.empty()) {
        Result<Void> error =
            makeError(StatusCode::kInvalidConfig, fmt::format("cannot find any unused target on node {}", nodeId));
        RETURN_AND_LOG_ON_ERROR(error);
      }

      auto diskIdx = unusedTargets.front().first;
      auto targetId = unusedTargets.front().second;
      unusedTargets.pop_front();
      XLOGF(INFO, "create target {} on disk {} of node {}", targetId, diskIdx, nodeId);

      storage::CreateTargetReq req;
      req.chainId = chain.chainId;
      req.targetId = targetId;
      req.diskIndex = diskIdx;
      req.allowExistingTarget = false;
      createTargetReqs.push_back(admin.create_target(nodeId, req));
      chain.targets.push_back(flat::ChainTargetSetting::create(targetId));
    }

    auto createTargetRes = folly::coro::blockingWait(folly::coro::collectAllWindowed(std::move(createTargetReqs), 32U));
    for (auto res : createTargetRes) RETURN_AND_LOG_ON_ERROR(res);

    chainSettings.push_back(chain);
  }

  RETURN_AND_LOG_ON_ERROR(folly::coro::blockingWait(admin.set_chains(chainSettings)));
  RETURN_AND_LOG_ON_ERROR(folly::coro::blockingWait(admin.set_chain_table(chainTableId, chainIds_[chainTableId])));
  XLOGF(INFO, "created chain table {} with {} targets and {} chains", chainTableId, numTargets, numChains);

  return Void{};
}

Result<Void> Cluster::createCrEcMapping(flat::ChainTableId crChainTableId,
                                        flat::ChainTableId ecChainTableId,
                                        uint32_t crGroupSize,
                                        uint32_t dataFragments,
                                        uint32_t parityFragments) {
  auto admin = fsClient_->client_for_admin();
  RETURN_AND_LOG_ON_ERROR(folly::coro::blockingWait(admin.add_cr_ec_mapping(flat::CrEcMappingId(1),
                                                                            crChainTableId,
                                                                            ecChainTableId,
                                                                            crGroupSize,
                                                                            dataFragments,
                                                                            parityFragments)));
  XLOGF(INFO,
        "created cr ec mapping table {} (group size: {}) -> table {} ({} + {})",
        crChainTableId,
        ecChainTableId,
        crGroupSize,
        dataFragments,
        parityFragments);
  return Void{};
}

constexpr std::string_view app_config_temp = R"(
allow_empty_node_id = false
node_id = {}
)";

constexpr std::string_view mgmtd_launcher_config_temp = R"(
cluster_id = 'ci_test'

[ib_devices]
default_pkey_index = 0

[[ib_devices.subnets]]
subnet = '192.0.2.0/25'
network_zones = [ 'A' ]

[[ib_devices.subnets]]
subnet = '192.0.2.128/25'
network_zones = [ 'B' ]

[[ib_devices.subnets]]
subnet = '198.51.100.0/24'
network_zones = [ 'C' ]

[kv_engine.fdb]
clusterFile = '{}'
)";

constexpr std::string_view mgmtd_main_config = R"(
[[common.log.categories]]
categories = [ '.' ]
handlers = [ 'normal' ]

[[common.log.handlers]]
async = true
name = 'normal'
start_level = 'NONE'
writer_type = 'FILE'
file_path = '{{{{ env.LOG_FILE }}}}'

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[server.service]
allow_heartbeat_from_unregistered = true
bootstrapping_length = '10s'
new_chain_bootstrap_interval = '10s'
heartbeat_fail_interval = '5s'
lease_length = '300s'
extend_lease_interval = '30s'
suspicious_lease_interval = '60s'
)";

constexpr std::string_view meta_main_config = R"(
[[common.log.categories]]
categories = [ '.' ]
handlers = [ 'normal' ]

[[common.log.handlers]]
async = true
name = 'normal'
start_level = 'NONE'
writer_type = 'FILE'
file_path = '{{{{ env.LOG_FILE }}}}'

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[server.mgmtd_client]
mgmtd_server_addresses = [ '{}' ]
auto_extend_client_session_interval = '2s'
auto_heartbeat_interval = '500ms'
auto_refresh_interval = '500ms'

[server.storage_client.traffic_control]
reallocate_channel = true

[server.meta]
allow_owner_change_immutable = true
time_granularity = '1ms'
dynamic_stripe = true
dynamic_stripe_initial = 1
dynamic_stripe_initial_file_size = '0'
dynamic_stripe_growth = 2
iflags_chain_allocation = true
idempotent_record_clean = '1min'
idempotent_record_expire = '5min'
idempotent_remove = true
idempotent_rename = true

[server.meta.gc]
gc_file_delay = '5s'
gc_file_delay_steps = []
gc_directory_delay_steps = []
gc_directory_delay = '0s'

[server.meta.meta_cache]
enable_read = {}

[server.kv_engine.fdb]
casual_read_risky = true
clusterFile = '{}'
externalClientPath = '/lib/libfdb_c.so'
)";

constexpr std::string_view meta_cache_directory_main_config = R"(
[[common.log.categories]]
categories = [ '.' ]
handlers = [ 'normal' ]

[[common.log.handlers]]
async = true
name = 'normal'
start_level = 'NONE'
writer_type = 'FILE'
file_path = '{{{{ env.LOG_FILE }}}}'

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[server.service]
cache_nodes = [ {} ]
shards_per_table = 128
max_clients = 4096
control_retry_interval = '200ms'
scan_interval = '500ms'

[server.service.mgmtd_client]
mgmtd_server_addresses = [ '{}' ]
auto_extend_client_session_interval = '2s'
auto_heartbeat_interval = '500ms'
auto_refresh_interval = '500ms'

[server.service.fdb]
clusterFile = '{}'
)";

constexpr std::string_view storage_main_config = R"(
[[common.log.categories]]
categories = [ '.' ]
handlers = [ 'normal' ]

[[common.log.handlers]]
async = true
name = 'normal'
start_level = 'NONE'
writer_type = 'FILE'
file_path = '{{{{ env.LOG_FILE }}}}'

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[server.allocate_worker]
min_remain_groups = 0
max_remain_groups = 1

[server.check_worker]
clean_up_expired_clients_interval = '10s'

[server.mgmtd]
mgmtd_server_addresses = [ '{}' ]
auto_extend_client_session_interval = '2s'
auto_heartbeat_interval = '500ms'
auto_refresh_interval = '500ms'

[server.storage]
verify_all_fragments = true

# A batchPut publishes one inline KeyRecord per key, so a large batch becomes one
# write RPC per key. Size this pool for the number of in-flight RPCs in a batch.
# Production runs this pool larger; size the test cluster accordingly.
[server.coroutines_pool_update]
coroutines_num = 1024

[server.targets]
target_paths = [ {} ]
allow_disk_without_uuid = true

[server.targets.storage_target]
enable_append_optimization = true
use_64kib_extents = true
use_buffer_io_for_read = true
use_buffer_io_for_write = true

[server.buffer_pool]
rdmabuf_count = 256
big_rdmabuf_count = 4

[server.reliable_forwarding]
retry_first_wait = '100ms'
retry_max_wait = '3s'
retry_total_time = '10min'

[server.sync_worker]
enable_paged_sync = true

[server.verify_worker]
enable_resync = true
enable_verify = true
offline_corrupted_target = true
verify_task_interval = '1h'
)";

constexpr std::string_view ec_worker_main_config = R"(
[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

{}
[server.service.mgmtd_client]
mgmtd_server_addresses = [ '{}' ]
auto_extend_client_session_interval = '2s'
auto_heartbeat_interval = '500ms'
auto_refresh_interval = '500ms'

[server.service.kv_engine.fdb]
clusterFile = '{}'

[server.service.user_info]
gid = 0
uid = 0
token = '{}'

[server.service.ec_convert]
chunk_scan_interval = '1s'
convert_mapping_ids = [ 1 ]
convert_older_than = '1s'
convert_buffer_num = 256
queue_batch_size = 4096
list_cr_chunks_batch_size = 4096
max_queue_per_chain = 4096
min_convert_size = '4KB'
flow_control = true

[server.service.ec_resync]
resync_target_scan_interval = '1s'
min_resync_chain_id = 1000000000
max_resync_chain_id = 2000000000
min_resync_target_id = 10000000000000
max_resync_target_id = 20000000000000
resync_progress_wait_time = '1s'
resync_offline_time = '5s'

[server.service.storage_client.traffic_control]
reallocate_channel = true
)";

constexpr std::string_view gc_worker_main_config = R"(
[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[[server.base.groups]]
[server.base.groups.listener]
listen_port = 0

[server.service.mgmtd_client]
mgmtd_server_addresses = [ '{}' ]
auto_extend_client_session_interval = '2s'
auto_heartbeat_interval = '500ms'
auto_refresh_interval = '500ms'

[server.service.storage_client]
implementation_type = 'Txn'

[server.service.storage_client.traffic_control]
reallocate_channel = true

[[server.service.kvcache_client.table_configs]]
name = 'test'
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1

[server.service]
gc_scan_interval = '2s'
gc_watermark_ratio = 0.0
gc_delete_batch_size = 128
gc_list_batch_size = 1024
enable_gc = true
enable_evict = true
abort_on_merge_failure = false
)";

constexpr std::string_view launcher_config_temp = R"(
cluster_id = 'ci_test'

[ib_devices]
default_pkey_index = 0

[[ib_devices.subnets]]
subnet = '192.0.2.0/25'
network_zones = [ 'A' ]

[[ib_devices.subnets]]
subnet = '192.0.2.128/25'
network_zones = [ 'B' ]

[[ib_devices.subnets]]
subnet = '198.51.100.0/24'
network_zones = [ 'C' ]

[mgmtd_client]
mgmtd_server_addresses = [ '{}' ]
)";

Result<Void> Cluster::prepareMgmtdConfig() {
  auto mgmtd_config = fmt::format(mgmtd_main_config);
  RETURN_AND_LOG_ON_ERROR(fdb_.init_node_config(flat::NodeType::MGMTD, mgmtd_config));

  mgmtd_app_config_path_ = path() / "mgmtd_app.toml";
  auto mgmtd_app_file = std::ofstream{mgmtd_app_config_path_};
  auto mgmtd_node_id = flat::NodeId{1};
  mgmtd_app_file << fmt::format(app_config_temp, mgmtd_node_id.toUnderType());

  mgmtd_launcher_config_path_ = path() / "mgmtd_launcher.toml";
  auto mgmtd_launcher_file = std::ofstream{mgmtd_launcher_config_path_};
  mgmtd_launcher_file << fmt::format(mgmtd_launcher_config_temp, fdb_.cluster_file());
  return Void{};
}

Result<Void> Cluster::prepareNodeConfig(net::Address mgmtd_addr) {
  // Mgmtd has already loaded its config cache. Publish through its RPC so the
  // templates containing the bound address are immediately visible to new nodes.
  net::Client client(fsClientConfig_.client());
  RETURN_AND_LOG_ON_ERROR(client.start());
  SCOPE_EXIT { client.stopAndJoin(); };
  mgmtd::MgmtdServiceStub stub(client.serdeCtx({mgmtd_addr}));
  auto setConfig = [&](flat::NodeType type, const std::string &content) -> Result<Void> {
    auto req = mgmtd::SetConfigReq::create("ci_test", type, content);
    req.user = flat::UserInfo{flat::Uid(0), flat::Gid(0), {}, kFDBToken};
    RETURN_AND_LOG_ON_ERROR(folly::coro::blockingWait(stub.setConfig(req, false)));
    return Void{};
  };

  auto meta_config =
      fmt::format(meta_main_config, mgmtd_addr, cfg_.enable_meta_cache() ? "true" : "false", fdb_.cluster_file());
  if (!cfg_.meta_monitor_collector().empty()) {
    meta_config += fmt::format(R"(
[common.monitor]
collect_period = '100ms'

[[common.monitor.reporters]]
type = 'monitor_collector'
[common.monitor.reporters.monitor_collector]
remote_ip = '{}'
)",
                               cfg_.meta_monitor_collector());
  }
  RETURN_AND_LOG_ON_ERROR(setConfig(flat::NodeType::META, meta_config));

  auto meta_cache_directory_config =
      fmt::format(meta_cache_directory_main_config, metaCacheDirectoryNodeId_, mgmtd_addr, fdb_.cluster_file());
  RETURN_AND_LOG_ON_ERROR(setConfig(flat::NodeType::META_CACHE_DIRECTORY, meta_cache_directory_config));

  std::string target_paths;
  for (uint32_t disk_idx = 0; disk_idx < cfg_.num_disks_per_server(); disk_idx++) {
    std::string target_path = fmt::format("'{}/node{{{{ app.nodeId }}}}-disk{}'", path(), disk_idx);
    if (disk_idx > 0) target_paths += ", ";
    target_paths += target_path;
  }

  auto storage_config = fmt::format(storage_main_config, mgmtd_addr, target_paths);
  RETURN_AND_LOG_ON_ERROR(setConfig(flat::NodeType::STORAGE, storage_config));

  std::string backup_disks;
  for (uint32_t node_idx = 0; node_idx < cfg_.num_ec_backup_nodes(); node_idx++) {
    for (uint32_t disk_idx = 0; disk_idx < cfg_.num_disks_per_server(); disk_idx++) {
      backup_disks += fmt::format("[[server.service.backup_disks]]\nnode_id = {}\ndisk_index = {}\n",
                                  firstStorageNodeId_ + node_idx,
                                  disk_idx);
    }
  }
  auto ec_worker_config = fmt::format(ec_worker_main_config, backup_disks, mgmtd_addr, fdb_.cluster_file(), kFDBToken);
  RETURN_AND_LOG_ON_ERROR(setConfig(flat::NodeType::EC_WORKER, ec_worker_config));

  auto gc_worker_config_str = fmt::format(gc_worker_main_config, mgmtd_addr);
  RETURN_AND_LOG_ON_ERROR(setConfig(flat::NodeType::GC_WORKER, gc_worker_config_str));

  meta_app_config_path_ = path() / "meta_app.toml";
  auto meta_app_file = std::ofstream{meta_app_config_path_};
  auto meta_node_id = flat::NodeId{2};
  meta_app_file << fmt::format(app_config_temp, meta_node_id.toUnderType());

  meta_cache_directory_app_config_path_ = path() / "meta_cache_directory_app.toml";
  auto meta_cache_directory_app_file = std::ofstream{meta_cache_directory_app_config_path_};
  meta_cache_directory_app_file << fmt::format(app_config_temp, metaCacheDirectoryNodeId_);

  general_launcher_config_path_ = path() / "launcher.toml";
  auto launcher_file = std::ofstream{general_launcher_config_path_};
  launcher_file << fmt::format(launcher_config_temp, mgmtd_addr);

  XLOGF(INFO, "creating target paths under {}", path());
  for (uint32_t node_idx = 0; node_idx < cfg_.num_storage_servers(); node_idx++) {
    for (uint32_t disk_idx = 0; disk_idx < cfg_.num_disks_per_server(); disk_idx++) {
      auto node_id = firstStorageNodeId_ + node_idx;
      std::string target_path = fmt::format("{}/node{}-disk{}", path(), node_id, disk_idx);
      boost::system::error_code ec{};
      boost::filesystem::create_directories(target_path, ec);
      if (ec.failed()) {
        Result<Void> error = makeError(StatusCode::kInvalidArg,
                                       fmt::format("create directory {} failed: {}", target_path, ec.message()));
        RETURN_AND_LOG_ON_ERROR(error);
      } else {
        XLOGF(INFO, "created target path at {}", target_path);
      }
    }
  }

  for (uint32_t i = 0; i < cfg_.num_storage_servers(); i++) {
    storage_app_config_path_.push_back(path() / ("storage_app_" + std::to_string(i) + ".toml"));
    auto storage_app_file = std::ofstream{storage_app_config_path_.back()};
    auto storage_node_id = flat::NodeId{firstStorageNodeId_ + i};
    storage_app_file << fmt::format(app_config_temp, storage_node_id.toUnderType());
    nodeIds_.push_back(storage_node_id);
  }

  for (uint32_t i = 0; i < cfg_.num_storage_servers(); i++) {
    ec_worker_app_config_path_.push_back(path() / ("ec_worker_app_" + std::to_string(i) + ".toml"));
    auto ec_worker_app_file = std::ofstream{ec_worker_app_config_path_.back()};
    auto ec_worker_node_id = flat::NodeId{firstEcWorkerNodeId_ + i};
    ec_worker_app_file << fmt::format(app_config_temp, ec_worker_node_id.toUnderType());
  }

  for (uint32_t i = 0; i < cfg_.num_storage_servers(); i++) {
    gc_worker_app_config_path_.push_back(path() / ("gc_worker_app_" + std::to_string(i) + ".toml"));
    auto gc_worker_app_file = std::ofstream{gc_worker_app_config_path_.back()};
    auto gc_worker_node_id = flat::NodeId{firstGcWorkerNodeId_ + i};
    gc_worker_app_file << fmt::format(app_config_temp, gc_worker_node_id.toUnderType());
  }

  return Void{};
}

bool Cluster::waitStorageNodeStatus(const std::vector<flat::NodeId> &nodeIds,
                                    flat::NodeStatus status,
                                    size_t maxRetries) {
  auto admin = fsClient_->client_for_admin();
  flat::NodeInfo *nodeInfo = nullptr;

  XLOGF(INFO,
        "waiting storage nodes {} moving to status {}",
        serde::toJsonString(nodeIds),
        magic_enum::enum_name(status));

  for (size_t retry = 0; retry < maxRetries; retry++) {
    if (retry > 0) std::this_thread::sleep_for(std::chrono::milliseconds(500));

    auto routingInfo = admin.routing_info();

    if (routingInfo) {
      bool allMatch = true;

      for (const auto &nodeId : nodeIds) {
        nodeInfo = routingInfo->getNode(nodeId);
        if (nodeInfo == nullptr) {
          XLOGF(INFO, "#{} cannot find storage node {}, routing info: {}", retry, nodeId, *routingInfo);
          allMatch = false;
          break;
        } else if (nodeInfo->status != status) {
          XLOGF(INFO,
                "#{} waiting storage node {} moving to status {}, current status {}, routing info: {}",
                retry,
                nodeId,
                magic_enum::enum_name(status),
                magic_enum::enum_name(nodeInfo->status),
                *routingInfo);
          allMatch = false;
          break;
        }
      }

      if (allMatch) {
        XLOGF(INFO, "all storage nodes {} in status {}", serde::toJsonString(nodeIds), magic_enum::enum_name(status));
        return true;
      }
    }
  }

  return false;
}

bool Cluster::waitStorageTargetStatus(const std::vector<flat::TargetId> &targetIds,
                                      flat::LocalTargetState localStatus,
                                      flat::PublicTargetState publicStatus,
                                      size_t maxRetries) {
  auto admin = fsClient_->client_for_admin();
  flat::TargetInfo *targetInfo = nullptr;

  XLOGF(INFO,
        "waiting storage targets {} moving to status {}/{}",
        serde::toJsonString(targetIds),
        magic_enum::enum_name(localStatus),
        magic_enum::enum_name(publicStatus));

  for (size_t retry = 0; retry < maxRetries; retry++) {
    if (retry > 0) std::this_thread::sleep_for(std::chrono::milliseconds(500));

    auto routingInfo = admin.routing_info();

    if (routingInfo) {
      bool allMatch = true;

      for (const auto &targetId : targetIds) {
        targetInfo = routingInfo->getTarget(targetId);
        if (targetInfo == nullptr) {
          XLOGF(INFO, "#{} cannot find storage target {}, routing info: {}", retry, targetId, *routingInfo);
          allMatch = false;
          break;
        } else if (localStatus != targetInfo->localState || publicStatus != targetInfo->publicState) {
          XLOGF(INFO,
                "#{} waiting storage target {} moving to status {}/{}, current status {}/{}, routing info: {}",
                retry,
                targetId,
                magic_enum::enum_name(localStatus),
                magic_enum::enum_name(publicStatus),
                magic_enum::enum_name(targetInfo->localState),
                magic_enum::enum_name(targetInfo->publicState),
                *routingInfo);
          allMatch = false;
          break;
        }
      }

      if (allMatch) {
        XLOGF(INFO,
              "all storage targets {} in status {}/{}",
              serde::toJsonString(targetIds),
              magic_enum::enum_name(localStatus),
              magic_enum::enum_name(publicStatus));
        return true;
      }
    }
  }

  return false;
}

bool Cluster::waitStorageChainStatus(const std::vector<flat::ChainId> &chainIds, size_t maxRetries) {
  auto admin = fsClient_->client_for_admin();

  XLOGF(INFO, "waiting storage chains {} to SERVING", serde::toJsonString(chainIds));

  for (size_t retry = 0; retry < maxRetries; retry++) {
    if (retry > 0) std::this_thread::sleep_for(std::chrono::milliseconds(500));

    auto routingInfo = admin.routing_info();

    if (routingInfo) {
      bool allMatch = true;

      for (const auto &chainId : chainIds) {
        auto ci = routingInfo->getChain(chainId);
        if (ci == nullptr) {
          XLOGF(INFO, "#{} cannot find chain {}, routing info: {}", retry, chainId, *routingInfo);
          allMatch = false;
          break;
        } else {
          bool serving = false;
          for (const auto &t : ci->targets) {
            auto ti = routingInfo->getTarget(t.targetId);
            if (ti == nullptr) {
              XLOGF(INFO, "#{} cannot find target {}, routing info: {}", retry, t.targetId, *routingInfo);
            } else if (ti->publicState == flat::PublicTargetState::SERVING) {
              serving = true;
            }
          }
          if (!serving) {
            allMatch = false;
            break;
          }
        }
      }

      if (allMatch) {
        XLOGF(INFO, "all storage chains {} SERVING", serde::toJsonString(chainIds));
        return true;
      }
    }
  }

  return false;
}

Result<flat::NodeId> Cluster::restartStorage(size_t index) {
  RETURN_AND_LOG_ON_ERROR(stopStorage(index));

  XLOGF(INFO, "### storage {} starting!\n\n\n", index);
  auto storage = std::make_unique<App<storage::StorageServer>>();
  RETURN_AND_LOG_ON_ERROR(storage->wait_start(storage_app_config_path_[index].string(),
                                              general_launcher_config_path_.string(),
                                              fmt::format("{}/storage-{}", log_path(), index),
                                              kStorageStartupTimeoutSeconds));
  XLOGF(INFO, "### storage {} started!\n\n\n", index);

  storages_[index] = std::move(storage);
  return nodeIds_[index];
}

Result<flat::NodeId> Cluster::stopStorage(size_t index) {
  assert(index < storages_.size());

  XLOGF(INFO, "### storage {} stopping!\n\n\n", index);
  auto &storage = storages_[index];

  if (storage != nullptr) {
    storage->stop_and_join();
    storage.reset();
    XLOGF(INFO, "### storage {} stopped!\n\n\n", index);
  } else {
    XLOGF(INFO, "### storage {} not found!\n\n\n", index);
  }

  return nodeIds_[index];
}

Result<Void> Cluster::restartEcWorkers() {
  for (size_t i = 0; i < ecWorkers_.size(); i++) {
    XLOGF(INFO, "### ec_worker {} stopping!\n\n\n", i);
    ecWorkers_[i]->stop_and_join();
    ecWorkers_[i].reset();
  }
  for (size_t i = 0; i < ecWorkers_.size(); i++) {
    XLOGF(INFO, "### ec_worker {} starting!\n\n\n", i);
    auto worker = std::make_unique<App<ec_worker::server::EcWorkerServer>>();
    RETURN_AND_LOG_ON_ERROR(worker->wait_start(ec_worker_app_config_path_[i].string(),
                                               general_launcher_config_path_.string(),
                                               fmt::format("{}/ec_worker-{}", log_path(), i),
                                               30,
                                               false /** subprocess */));
    ecWorkers_[i] = std::move(worker);
    XLOGF(INFO, "### ec_worker {} started!\n\n\n", i);
  }
  return Void{};
}

std::shared_ptr<hf3fs::flat::RoutingInfo> Cluster::getRoutingInfo() {
  auto routingInfo = fsClient_->mgmtd_client()->getRoutingInfo();
  if (routingInfo == nullptr) {
    return nullptr;
  }
  return routingInfo->raw();
}

}  // namespace hf3fs::testing
