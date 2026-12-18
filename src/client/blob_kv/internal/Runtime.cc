#include "client/blob_kv/internal/Runtime.h"

#include <cerrno>
#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/init/Init.h>
#include <folly/init/Phase.h>
#include <folly/logging/LogConfigParser.h>
#include <stdexcept>

#include "client/blob_kv/internal/ClientSession.h"
#include "common/logging/LogInit.h"
#include "common/net/Waiter.h"
#include "common/utils/RenderConfig.h"
#include "common/utils/SysResource.h"
#include "fbs/mgmtd/ClientSessionData.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::blob_kv::internal {
namespace {

void ensureMonitorInited(const monitor::Monitor::Config &config) {
  if (config.reporters_length() == 0) return;
  struct ProcessMonitor {
    explicit ProcessMonitor(const monitor::Monitor::Config &input)
        : config(input.clone()) {
      auto result = monitor::Monitor::start(config);
      if (!result) {
        XLOGF(WARN, "BlobKvLib: Monitor start failed: {}, continuing without monitoring", result.error());
      }
    }
    // Constructed after Monitor and its collector, so stop before either is destroyed.
    ~ProcessMonitor() { monitor::Monitor::stop(); }
    const monitor::Monitor::Config config;
  };
  static const ProcessMonitor processMonitor(config);
  if (processMonitor.config.toToml() != config.toToml()) {
    XLOG(WARN, "BlobKvLib: Monitor configuration differs from the first SDK client; restart the process to change it");
  }
}

// Like KvCacheLib, pin reloads to the real config path resolved at startup.
Path findRealPath(const Path &path) {
  boost::system::error_code ec;
  auto real = boost::filesystem::canonical(path, ec);
  if (ec) {
    XLOGF(WARN, "BlobKvLib: failed to resolve real path for {}: {}", path, ec.message());
    return path;
  }
  if (real != path) XLOGF(INFO, "BlobKvLib: resolved config path: {} -> {}", path, real);
  return real;
}

// Like KvCacheLib, render the file as a template before parsing it.
Result<Void> updateConfigFile(const Path &path,
                              const flat::AppInfo &appInfo,
                              config::IConfig &config,
                              std::string &lastContent,
                              bool isHotUpdate) {
  std::string content;
  if (!folly::readFile(path.c_str(), content)) {
    return makeError(StatusCode::kIOError, fmt::format("Read config {} failed: {}", path, folly::errnoStr(errno)));
  }
  if (isHotUpdate && content == lastContent) return Void{};
  lastContent = std::move(content);
  auto renderRes = renderConfig(lastContent, &appInfo);
  RETURN_ON_ERROR(renderRes);
  RETURN_ON_ERROR(config.atomicallyUpdate(std::string_view(*renderRes), isHotUpdate));
  if (isHotUpdate) XLOGF(INFO, "BlobKvLib: config hot-reloaded successfully: {}", path);
  return Void{};
}

// `cluster.toml` reuses `TableConfig` under `[blob_kv]`, but `max_inline_meta_chunk_size` and `max_key_len` are
// per-table (not inherited by `Runtime::makeTableRecord`). Reject non-default values explicitly so editing
// `cluster.toml` never becomes a silent no-op; if cluster-wide defaults are desired later, wire this check and
// `makeTableRecord` together.
Result<Void> validateClusterTableDefaults(const TableConfig &defaults) {
  if (defaults.max_inline_meta_chunk_size() != 0) {
    return makeError(StatusCode::kConfigInvalidValue,
                     "cluster_config [blob_kv].max_inline_meta_chunk_size is not inherited by new tables and must be "
                     "0; enable SSD inline values per table via createTable or blob_kv_maintenance");
  }
  if (defaults.max_key_len() != kMaxKeyLen) {
    return makeError(StatusCode::kConfigInvalidValue,
                     fmt::format("cluster_config [blob_kv].max_key_len is not inherited by new tables and must be {}; "
                                 "configure longer keys per table via createTable or blob_kv_maintenance",
                                 kMaxKeyLen));
  }
  return Void{};
}

void ensureFollyInited() {
  [[maybe_unused]] static bool inited = [] {
    const auto phase = folly::get_process_phase();
    if (phase == folly::ProcessPhase::Init) {
      folly::init(nullptr, nullptr, folly::InitOptions().removeFlags(false).useGFlags(false).fatalSignals(0));
    } else if (phase == folly::ProcessPhase::Exit) {
      throw std::runtime_error("Cannot initialize BlobKvLib while the process is exiting");
    }
    return true;
  }();
}

std::string hostnameOrThrow(bool physicalMachineName, std::string_view name) {
  auto hostname = SysResource::hostname(physicalMachineName);
  if (!hostname) throw std::runtime_error(fmt::format("Get {} failed: {}", name, hostname.error()));
  return std::move(*hostname);
}

// Same template inputs as KvCacheLib: hostname, podname, pid and releaseVersion.
flat::AppInfo makeAppInfo(const std::string &hostname, const std::string &podname) {
  flat::AppInfo appInfo;
  appInfo.hostname = hostname;
  appInfo.podname = podname;
  appInfo.pid = SysResource::pid();
  appInfo.releaseVersion = flat::ReleaseVersion::fromVersionInfo();
  return appInfo;
}

// File handlers do not create directories, and rendered paths (for example per
// task and pid) usually name new ones. Unparsable configs are left to initOrDie.
void ensureLogDirectories(const std::string &logConfig) {
  folly::LogConfig parsed;
  try {
    parsed = folly::parseLogConfig(logConfig);
  } catch (const std::exception &) {
    return;
  }
  for (const auto &[name, handler] : parsed.getHandlerConfigs()) {
    if (!handler.type || (*handler.type != "file" && *handler.type != "event")) continue;
    auto path = handler.options.find("path");
    if (path == handler.options.end()) continue;
    const auto directory = Path(path->second).parent_path();
    if (directory.empty()) continue;
    boost::system::error_code ec;
    boost::filesystem::create_directories(directory, ec);
    if (ec) {
      throw std::runtime_error(
          fmt::format("Create directory {} for log handler {} failed: {}", directory, name, ec.message()));
    }
  }
}

}  // namespace

Runtime::Runtime(const std::string &configPath)
    : configPath_(findRealPath(Path(configPath))),
      physicalHostname_(hostnameOrThrow(/*physicalMachineName=*/true, "physical hostname")),
      podName_(hostnameOrThrow(/*physicalMachineName=*/false, "pod name")),
      appInfo_(makeAppInfo(physicalHostname_, podName_)),
      keyClientId_(ClientId::random(physicalHostname_)),
      chunkClientId_(ClientId::random(physicalHostname_)) {
  SCOPE_FAIL { close(); };
  ensureFollyInited();
  auto loaded = loadConfig();
  if (!loaded) throw std::runtime_error(fmt::format("Load config from {} failed: {}", configPath, loaded.error()));
  if (serviceConfig_.create_log_directories()) ensureLogDirectories(serviceConfig_.log());
  logging::initOrDie(serviceConfig_.log());
  ibRuntime_.emplace(serviceConfig_.ib_devices());
  // Initialize Waiter before ProcessMonitor so LIFO exit teardown stops MonitorCollectorClient before ~Waiter().
  (void)net::Waiter::instance();
  ensureMonitorInited(serviceConfig_.monitor());
  netClient_ = std::make_unique<net::Client>(serviceConfig_.net_client(), "BlobKvLib");
  auto netResult = netClient_->start("BlobKvLib");
  if (!netResult) throw std::runtime_error(fmt::format("Start net client failed: {}", netResult.error()));

  keyMgmtd_ = makeMgmtdClient(clusterConfig_.key_cluster_id(), clusterConfig_.key_mgmtd(), keyClientId_, "key");
  const bool sameCluster =
      clusterConfig_.chunk_cluster_id().empty() || clusterConfig_.chunk_cluster_id() == clusterConfig_.key_cluster_id();
  chunkMgmtd_ =
      sameCluster
          ? makeMgmtdClient(clusterConfig_.key_cluster_id(), clusterConfig_.key_mgmtd(), chunkClientId_, "chunk")
          : makeMgmtdClient(clusterConfig_.chunk_cluster_id(), clusterConfig_.chunk_mgmtd(), chunkClientId_, "chunk");
  client_ = std::make_unique<Client>(keyClientId_,
                                     chunkClientId_,
                                     clusterConfig_.blob_kv(),
                                     serviceConfig_.blob_kv(),
                                     serviceConfig_.key_store(),
                                     *keyMgmtd_,
                                     serviceConfig_.chunk_store(),
                                     *chunkMgmtd_);
  auto started = client_->start(&netClient_->tpg().bgThreadPool().randomPick());
  if (!started) {
    throw std::runtime_error(fmt::format("Start blob_kv client failed: {}", started.error()));
  }
  const auto &blobKvConfig = clusterConfig_.blob_kv();
  const auto &chunkClusterId =
      clusterConfig_.chunk_cluster_id().empty() ? clusterConfig_.key_cluster_id() : clusterConfig_.chunk_cluster_id();
  XLOGF(
      INFO,
      "BlobKvLib initialized: release={} features={} service_config={} cluster_config={} key={}({}@{}) chunk={}({}@{})",
      appInfo_.releaseVersion,
      TableFeatures::supported(),
      configPath_,
      clusterConfigPath_,
      clusterConfig_.key_cluster_id(),
      blobKvConfig.key_chain_table_id(),
      blobKvConfig.key_chain_table_version(),
      chunkClusterId,
      blobKvConfig.chunk_chain_table_id(),
      blobKvConfig.chunk_chain_table_version());
  backgroundRunner_ = std::make_unique<BackgroundRunner>(netClient_->tpg().bgThreadPool());
  backgroundRunner_->start(
      "ReloadConfig",
      [this] { return tryReloadConfig(); },
      serviceConfig_.check_config_interval_getter());
}

Runtime::~Runtime() { close(); }

Result<Void> Runtime::loadConfig() {
  RETURN_ON_ERROR(updateConfigFile(configPath_, appInfo_, serviceConfig_, lastConfig_.first, /*isHotUpdate=*/false));
  clusterConfigPath_ = Path(serviceConfig_.cluster_config());
  if (clusterConfigPath_.is_relative()) clusterConfigPath_ = configPath_.parent_path() / clusterConfigPath_;
  clusterConfigPath_ = findRealPath(clusterConfigPath_);
  RETURN_ON_ERROR(
      updateConfigFile(clusterConfigPath_, appInfo_, clusterConfig_, lastConfig_.second, /*isHotUpdate=*/false));
  serviceConfig_.pinMonitorConfig();
  RETURN_ON_ERROR(validateClusterTableDefaults(clusterConfig_.blob_kv()));
  return validateConfig(clusterConfig_.blob_kv(), serviceConfig_.blob_kv());
}

CoTask<void> Runtime::tryReloadConfig() {
  if (serviceConfig_.check_config_interval() == 0_s) co_return;
  const auto reload = [this](const Path &path, config::IConfig &config, std::string &lastContent) {
    auto result = updateConfigFile(path, appInfo_, config, lastContent, /*isHotUpdate=*/true);
    if (!result) XLOGF(WARN, "BlobKvLib: hot update config failed for {}: {}", path, result.error());
  };
  reload(configPath_, serviceConfig_, lastConfig_.first);
  reload(clusterConfigPath_, clusterConfig_, lastConfig_.second);
  co_return;
}

std::shared_ptr<hf3fs::client::MgmtdClientForClient> Runtime::makeMgmtdClient(
    const std::string &clusterId,
    const hf3fs::client::MgmtdClientForClient::Config &config,
    const ClientId &clientId,
    std::string_view storeRole) {
  auto ctxCreator = [this](net::AddressList addresses) { return netClient_->serdeCtx(std::move(addresses)); };
  auto mgmtd = std::make_shared<hf3fs::client::MgmtdClientForClient>(
      clusterId,
      std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(std::move(ctxCreator)),
      config);
  mgmtd->setClientSessionPayload(
      {clientId.uuid.toHexString(),
       flat::NodeType::CLIENT,
       flat::ClientSessionData::create(
           physicalHostname_,
           fmt::format("{}-{}: {} pid={}", serviceConfig_.client_name(), storeRole, podName_, SysResource::pid()),
           std::vector<flat::ServiceGroupInfo>{},
           flat::ReleaseVersion::fromVersionInfo()),
       flat::UserInfo{}});
  folly::coro::blockingWait(mgmtd->start(&netClient_->tpg().bgThreadPool().randomPick()));
  auto refresh = folly::coro::blockingWait(mgmtd->refreshRoutingInfo(/*force=*/false, "blob_kv_lib_startup"));
  if (!refresh)
    throw std::runtime_error(fmt::format("Refresh routing info of cluster {} failed: {}", clusterId, refresh.error()));
  auto session = folly::coro::blockingWait(establishClientSession(*mgmtd));
  if (!session)
    throw std::runtime_error(
        fmt::format("Establish client session on cluster {} failed: {}", clusterId, session.error()));
  return mgmtd;
}

Client &Runtime::client() const {
  if (closed_ || !client_) throw std::runtime_error("BlobKV client runtime is closed");
  return *client_;
}

folly::CPUThreadPoolExecutor &Runtime::requestExecutor() const {
  client();
  return netClient_->tpg().procThreadPool().randomPick();
}

TableRecord Runtime::makeTableRecord(const Uuid &id, std::string_view name, uint64_t createdAtUs) const {
  const auto &config = clusterConfig_.blob_kv();
  return {.id = id,
          .name = std::string(name),
          .keyCluster = clusterConfig_.key_cluster_id(),
          .chunkCluster = clusterConfig_.chunk_cluster_id().empty() ? clusterConfig_.key_cluster_id()
                                                                    : clusterConfig_.chunk_cluster_id(),
          .keyChainTableId = config.key_chain_table_id().toUnderType(),
          .keyChainTableVersion = config.key_chain_table_version().toUnderType(),
          .chunkChainTableId = config.chunk_chain_table_id().toUnderType(),
          .chunkChainTableVersion = config.chunk_chain_table_version().toUnderType(),
          .keyChainMapper = config.key_chain_mapper(),
          .chunkChainMapper = config.chunk_chain_mapper(),
          .chunkSize = config.chunk_size(),
          .footerReserved = config.footer_reserved(),
          .maxValueSize = config.max_value_size(),
          .createdAtUs = createdAtUs,
          .features = TableFeatures::defaultForNewTable()};
}

Result<TableConfig> Runtime::tableConfig(const TableRecord &record) const {
  RETURN_ON_ERROR(validateTableRecord(record));
  RETURN_ON_ERROR(record.features.checkReadable(record.name));
  const auto &chunkCluster =
      clusterConfig_.chunk_cluster_id().empty() ? clusterConfig_.key_cluster_id() : clusterConfig_.chunk_cluster_id();
  if (record.keyCluster != clusterConfig_.key_cluster_id() || record.chunkCluster != chunkCluster) {
    return makeError(StatusCode::kInvalidConfig, "Table placement differs from runtime configuration");
  }
  TableConfig config;
  config.set_key_max_meta_chunk_size(clusterConfig_.blob_kv().key_max_meta_chunk_size());
  config.set_key_chain_table_id(flat::ChainTableId(record.keyChainTableId));
  config.set_key_chain_table_version(flat::ChainTableVersion(record.keyChainTableVersion));
  config.set_chunk_chain_table_id(flat::ChainTableId(record.chunkChainTableId));
  config.set_chunk_chain_table_version(flat::ChainTableVersion(record.chunkChainTableVersion));
  config.set_key_chain_mapper(record.keyChainMapper);
  config.set_chunk_chain_mapper(record.chunkChainMapper);
  config.set_chunk_size(Size(record.chunkSize));
  config.set_footer_reserved(Size(record.footerReserved));
  config.set_max_value_size(Size(record.maxValueSize));
  config.set_max_inline_meta_chunk_size(record.maxInlineMetaChunkSize);
  config.set_max_key_len(effectiveMaxKeyLen(record));
  RETURN_ON_ERROR(client().validateTableConfig(config));
  return config;
}

void Runtime::close() {
  if (closed_) return;
  closed_ = true;
  if (backgroundRunner_) {
    folly::coro::blockingWait(backgroundRunner_->stopAll());
    backgroundRunner_.reset();
  }
  if (client_) {
    client_->stop();
    client_.reset();
  }
  if (chunkMgmtd_) folly::coro::blockingWait(chunkMgmtd_->stop());
  if (keyMgmtd_) folly::coro::blockingWait(keyMgmtd_->stop());
  chunkMgmtd_.reset();
  keyMgmtd_.reset();
  if (netClient_) {
    netClient_->stopAndJoin();
    netClient_.reset();
  }
  ibRuntime_.reset();
}

}  // namespace hf3fs::blob_kv::internal
