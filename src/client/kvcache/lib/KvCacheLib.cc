#include "client/kvcache/lib/KvCacheLib.h"

#include <algorithm>
#include "common/net/ib/LocalShm.h"
#include <folly/ScopeGuard.h>
#include <folly/executors/GlobalExecutor.h>
#include <folly/executors/thread_factory/InitThreadFactory.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/init/Init.h>
#include <folly/logging/xlog.h>
#include <numa.h>

#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/lib/Conv.h"
#include "client/kvcache/lib/IoBufHandle.h"
#include "client/kvcache/lib/KvCacheLibConfig.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "common/app/AppInfo.h"
#include "common/app/ClientId.h"
#include "common/logging/LogInit.h"
#include "common/monitor/Monitor.h"
#include "common/net/Client.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FileUtils.h"
#include "common/utils/RenderConfig.h"
#include "common/utils/StringUtils.h"
#include "common/utils/SysResource.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/Rpc.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::kvcache::lib {

namespace {

/// Convert microseconds timeout to optional<uint64_t> microseconds for KvCacheClient.
/// 0 means no timeout (returns std::nullopt).
std::optional<uint64_t> toTimeoutUs(uint64_t timeout_us) {
  if (timeout_us == 0) return std::nullopt;
  return timeout_us;
}

/// Resolve symlinks in a path, returning the canonical (real) path.
/// If resolution fails (e.g. path doesn't exist yet), returns the original path unchanged.
Path findRealPath(const Path &path) {
  boost::system::error_code ec;
  auto real = boost::filesystem::canonical(path, ec);
  if (ec) {
    XLOGF(WARN, "KvCacheLib: failed to resolve real path for {}: {}", path, ec.message());
    return path;
  }
  if (real != path) {
    XLOGF(INFO, "KvCacheLib: config path contains symlinks: {} -> {}", path, real);
  }
  return real;
}

/// Loads a config file into `config` with cold semantics. Returns the raw (unrendered) content.
template <typename Config>
hf3fs::Result<std::string> loadConfigFile(const std::string &path, const flat::AppInfo &appInfo, Config &config) {
  auto result = [&]() -> hf3fs::Result<std::string> {
    // loadFile() reads a missing file as empty, which would start with all defaults.
    if (!boost::filesystem::exists(path)) {
      return makeError(StatusCode::kInvalidArg, fmt::format("config file {} not found", path));
    }
    auto content = loadFile(Path(path));
    RETURN_ON_ERROR(content);
    auto rendered = renderConfig(*content, &appInfo);
    RETURN_ON_ERROR(rendered);
    RETURN_ON_ERROR(config.atomicallyUpdate(std::string_view(*rendered), /*isHotUpdate=*/false));
    return std::move(*content);
  }();
  if (!result) {
    XLOGF(ERR, "KvCacheLib: failed to load config file {}: {}", path, result.error());
  }
  return result;
}

/// create(): KvCacheLibConfig loaded from a local file, and reloaded as a hot update when the file changes.
class FileConfigReloader {
 public:
  FileConfigReloader(const std::string &path, const flat::AppInfo &appInfo)
      : path_(path),
        realPath_(findRealPath(Path(path)).string()),
        appInfo_(appInfo) {}

  const KvCacheLibConfig &config() const { return config_; }
  const std::string &path() const { return path_; }
  const std::string &realPath() const { return realPath_; }

  // Initial load, applied with cold semantics.
  hf3fs::Result<hf3fs::Void> load() {
    auto content = loadConfigFile(realPath_, appInfo_, config_);
    RETURN_ON_ERROR(content);
    lastContent_ = std::move(*content);
    return hf3fs::Void{};
  }

  // Periodic reload, applied with hot semantics. Unchanged content and content that already failed are skipped.
  void reload() {
    auto contentRes = loadFile(Path(realPath_));
    if (!contentRes) {
      XLOGF(WARN, "KvCacheLib: read config file {} (real: {}) failed: {}", path_, realPath_, contentRes.error());
      return;
    }
    std::string content = std::move(*contentRes);
    if (content == lastContent_ || content == lastFailedContent_) {
      return;
    }
    auto renderRes = renderConfig(content, &appInfo_);
    if (!renderRes) {
      XLOGF(WARN, "KvCacheLib: render config failed: {}", renderRes.error());
      lastFailedContent_ = std::move(content);
      return;
    }
    auto updateRes = config_.atomicallyUpdate(std::string_view(*renderRes), /*isHotUpdate=*/true);
    if (!updateRes) {
      XLOGF(WARN, "KvCacheLib: hot update config failed: {}", updateRes.error());
      lastFailedContent_ = std::move(content);
      return;
    }
    XLOGF(INFO, "KvCacheLib: config hot-reloaded successfully");
    lastContent_ = std::move(content);
    lastFailedContent_.clear();
  }

 private:
  std::string path_;      // Original path from user (may contain symlinks).
  std::string realPath_;  // Resolved path with symlinks expanded (used for loading).
  const flat::AppInfo &appInfo_;
  std::string lastContent_;        // Raw content (before rendering) of the applied config, for change detection.
  std::string lastFailedContent_;  // Last raw content that failed hot update, to suppress repeated logs.
  KvCacheLibConfig config_;
};

hf3fs::Result<hf3fs::Void> establishClientSession(client::IMgmtdClientForClient &mgmtdClient) {
  return folly::coro::blockingWait([&]() -> CoTryTask<void> {
    auto retryInterval = std::chrono::milliseconds(10);
    constexpr auto maxRetryInterval = std::chrono::milliseconds(1000);
    hf3fs::Result<hf3fs::Void> res = hf3fs::Void{};
    for (int i = 0; i < 40; ++i) {
      res = co_await mgmtdClient.extendClientSession();
      if (res) break;
      XLOGF(CRITICAL, "KvCacheLib: establish client session failed: {}\nretryCount: {}", res.error(), i);
      co_await folly::coro::sleep(retryInterval);
      retryInterval = std::min(2 * retryInterval, maxRetryInterval);
    }
    co_return res;
  }());
}

/// A started net::Client and an MgmtdClient on it, constructed but not started. Both keep references to their
/// configs. Members are destroyed in reverse order, so MgmtdClient stops before its net::Client.
struct MgmtdClients {
  std::unique_ptr<net::Client> netClient;
  std::shared_ptr<client::MgmtdClientForClient> mgmtdClient;
};

hf3fs::Result<MgmtdClients> startMgmtdClients(const String &clusterId,
                                              const net::Client::Config &clientConfig,
                                              const client::MgmtdClientForClient::Config &mgmtdConfig) {
  auto netClient = std::make_unique<net::Client>(clientConfig);
  if (auto res = netClient->start(); !res) {
    XLOGF(ERR, "KvCacheLib: net::Client start failed: {}", res.error());
    return makeError(res.error());
  }
  auto ctxCreator = [netClient = netClient.get()](net::AddressList addr) {
    return netClient->serdeCtx(std::move(addr));
  };
  auto mgmtdClient = std::make_shared<client::MgmtdClientForClient>(
      clusterId,
      std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(std::move(ctxCreator)),
      mgmtdConfig);
  return MgmtdClients{std::move(netClient), std::move(mgmtdClient)};
}

/// Helper to construct an InvalidArg Status.
inline Status makeInvalidArgStatus(std::string msg) {
  return Status{.code_ = static_cast<int32_t>(StatusCode::kInvalidArg), .message = std::move(msg)};
}

/// Status of IO after the client is shut down.
inline Status shutDownStatus() {
  return Status{.code_ = static_cast<int32_t>(StorageClientCode::kNotInitialized),
                .message = "KvCacheLib client is shut down"};
}

/// Fill a vector of size `count` with the same InvalidArg error.
template <typename T>
std::vector<T> makeErrorVec(size_t count, std::string msg) {
  return std::vector<T>(count, makeInvalidArgStatus(std::move(msg)));
}

/// Validate that all items in a batch that carry a buffer share the same active NUMA node.
/// Requests without a buffer (zero-length blobs) have no data to move, hence no NUMA
/// affinity: `getNumaNode(i)` returns std::nullopt for them and they are exempt from validation.
/// A request WITH a buffer must still carry an active node — numa_node == -1 or an inactive
/// placeholder slot fails with kInvalidArg, so a real buffer can never silently lose its NUMA affinity.
/// Returns the validated numa_node (>= 0) on success; -1 if non-NUMA mode, count == 0, or no
/// request in the batch carries a buffer (caller falls back to the round-robin executor).
/// On failure, fills *errOut and returns -1.
template <typename T, typename GetNumaNode>
int validateNumaBatch(const char *op,
                      size_t count,
                      const std::vector<std::unique_ptr<CPUExecutorGroup>> &numaExecutors,
                      GetNumaNode &&getNumaNode,
                      std::vector<T> *errOut) {
  int numaNodeCount = static_cast<int>(numaExecutors.size());
  if (numaNodeCount <= 0 || count == 0) {
    return -1;
  }
  bool seen = false;
  int batchNuma = -1;
  size_t batchNumaIdx = 0;
  for (size_t i = 0; i < count; ++i) {
    std::optional<int> n = getNumaNode(i);
    if (!n.has_value()) {
      continue;  // no buffer → no NUMA affinity
    }
    if (!seen) {
      seen = true;
      batchNuma = *n;
      batchNumaIdx = i;
      continue;
    }
    if (*n != batchNuma) {
      XLOGF(WARN,
            "KvCacheLib: {} batch has mixed NUMA nodes: req[{}]={}, req[{}]={}",
            op,
            batchNumaIdx,
            batchNuma,
            i,
            *n);
      *errOut = makeErrorVec<T>(count, fmt::format("mixed NUMA nodes in {} batch", op));
      return -1;
    }
  }
  if (!seen) {
    return -1;
  }
  if (batchNuma < 0 || batchNuma >= numaNodeCount) {
    XLOGF(WARN, "KvCacheLib: {} batch has invalid NUMA node {}, expected [0, {})", op, batchNuma, numaNodeCount);
    *errOut = makeErrorVec<T>(count, fmt::format("invalid NUMA node {}, expected [0, {})", batchNuma, numaNodeCount));
    return -1;
  }
  if (numaExecutors[batchNuma] == nullptr) {
    XLOGF(WARN, "KvCacheLib: {} batch targets inactive NUMA node {}", op, batchNuma);
    *errOut = makeErrorVec<T>(count, fmt::format("inactive NUMA node {} in {} batch", batchNuma, op));
    return -1;
  }
  return batchNuma;
}

}  // namespace

std::shared_ptr<IoBufHandle> KvCacheLibClient::register_io_buf(uint8_t *data, size_t size, int numa_node) const {
  auto res = registerIoBuf(data, size, numa_node);
  if (!res) {
    XLOGF(ERR, "KvCacheLib: failed register io buf: {}", res.error().describe());
    return nullptr;
  }
  return res.value();
}

std::shared_ptr<IoBufHandle> KvCacheLibClient::sub_slice(const IoBufHandle &handle,
                                                         uint64_t offset,
                                                         uint64_t length) const {
  return sliceIoBuf(handle, offset, length);
}

// ============================================================================
// KvCacheLibImplClient — real implementation backed by KvCacheClient
// ============================================================================

class KvCacheLibImplClient final : public KvCacheLibClient, public std::enable_shared_from_this<KvCacheLibImplClient> {
 public:
  ~KvCacheLibImplClient() override { shutdown(); }

  Result<std::shared_ptr<KvCacheLibTable>> open_table(const std::string &name) override;

  std::string app_config() const override { return runtimeUpdater_ ? runtimeUpdater_->appConfig() : std::string(); }

  void shutdown() override;

  // IO of the tables.
  std::vector<Result<ReadResponse>> check(const std::string &table,
                                          const BlobKey *keys,
                                          size_t count,
                                          uint64_t timeout_us);
  std::vector<Result<ReadResponse>> read(const std::string &table,
                                         ReadRequest *reqs,
                                         size_t count,
                                         const ReadOptions &options);
  std::vector<Status> write(const std::string &table, WriteRequest *reqs, size_t count, uint64_t timeout_us);
  std::vector<Status> remove(const std::string &table, const BlobKey *keys, size_t count, uint64_t timeout_us);

  // Internal state.
  flat::AppInfo appInfo;  // Template rendering context (hostname, clusterId, tags, ...).

  // Set by shutdown(); later IO of the tables fails instead of using torn-down components.
  std::atomic<bool> stopped_{false};

  // Config. Only the members of the factory that created this client are set. They are declared before the
  // clients below, which keep references to them, so they are destroyed after those clients.
  std::unique_ptr<FileConfigReloader> fileReloader_;       // create()
  std::unique_ptr<KvCacheLauncherConfig> launcherConfig_;  // createFromMgmtd(): read once at startup
  std::unique_ptr<RuntimeConfigUpdater> runtimeUpdater_;   // createFromMgmtd(): updated through mgmtd
  // Points into the config above; set by startKvCache().
  const CPUExecutorGroup::Config *numaExecutorConfig_ = nullptr;
  bool bindCpuCores_ = false;

  std::unique_ptr<net::Client> client;
  std::shared_ptr<client::MgmtdClientForClient> mgmtdClient;
  std::unique_ptr<hf3fs::kvcache::KvCacheClient> kvClient;
  std::unique_ptr<BackgroundRunner> backgroundRunner;
  bool ibStarted = false;
  bool monitorStarted = false;

  // NUMA-aware executor groups (empty in non-NUMA mode).
  // Indexed by physical NUMA node ID; inactive placeholder slots are nullptr.
  int numaNodeCount_ = 0;
  std::vector<std::unique_ptr<CPUExecutorGroup>> numaExecutors_;
  std::vector<int> activeNumaNodes_;
  mutable std::atomic<size_t> numaRR_{0};

  // TODO: Implement proper user info retrieval (for example, via configuration).
  flat::UserInfo getUserInfo() const { return flat::UserInfo{}; }

  auto &executor() { return client->tpg().procThreadPool().randomPick(); }

  /// Pick an executor: round-robin across active NUMA executors if in NUMA mode, else proc pool.
  ///
  /// This would be used in remove and check to avoid syncing among numa nodes.
  folly::CPUThreadPoolExecutor &pickExec() {
    if (!activeNumaNodes_.empty()) {
      auto idx = numaRR_.fetch_add(1, std::memory_order_relaxed) % activeNumaNodes_.size();
      return numaExecutors_[activeNumaNodes_[idx]]->pickNextFree();
    }
    return executor();
  }

  /// Pick the executor for a specific NUMA node (validated active by validateNumaBatch).
  ///
  /// This would be used in set and get to avoid memory computing among numa nodes.
  folly::CPUThreadPoolExecutor &pickExecForNuma(int numaNode) {
    if (numaNodeCount_ > 0) {
      return numaExecutors_[numaNode]->pickNextFree();
    }
    return executor();
  }

  // ---- Startup, run once by the factories; each step logs its own error ----

  // create(): everything from one local file, polled for hot updates.
  hf3fs::Result<hf3fs::Void> initFromFile(const std::string &configPath);

  // createFromMgmtd(): launcher file read once, runtime config from mgmtd.
  hf3fs::Result<hf3fs::Void> initFromMgmtd(const std::string &launcherPath, RuntimeConfigType configType);

  hf3fs::Result<hf3fs::Void> initAppInfo();

  // Logging, IBManager and Monitor, process-wide and started once.
  // Config is KvCacheLibConfig or KvCacheLauncherConfig, which share these sections.
  template <typename Config>
  hf3fs::Result<hf3fs::Void> startGlobals(const Config &config);

  // The long-lived net::Client and MgmtdClient, see startMgmtdClients().
  hf3fs::Result<hf3fs::Void> startClients(const net::Client::Config &clientConfig,
                                          const client::MgmtdClientForClient::Config &mgmtdConfig);

  // Sets the session payload and starts MgmtdClient without its background tasks (periodic routing refresh
  // and session renewal); each factory calls mgmtdClient->startBackgroundTasks() at its own point.
  void startMgmtd(flat::NodeType sessionType);

  hf3fs::Result<hf3fs::Void> refreshRoutingInfo();

  // createFromMgmtd() phase one: temporary clients built from the launcher config load the universal tags and apply
  // the latest runtime config, then stop. They neither open a client session nor fetch routing info.
  hf3fs::Result<hf3fs::Void> bootstrap(flat::NodeType nodeType);

  // Fills the host's universal tags, available to config templates like in FUSE.
  hf3fs::Result<hf3fs::Void> loadUniversalTags(client::MgmtdClientForClient &mgmtd);

  // Applies the latest runtime config published in mgmtd, cold as the first one.
  hf3fs::Result<hf3fs::Void> fetchRuntimeConfig(client::MgmtdClientForClient &mgmtd, flat::NodeType nodeType);

  hf3fs::Result<hf3fs::Void> establishSession();

  // KvCacheClient. Config is KvCacheLibConfig or KvCacheRuntimeConfig, which share these sections.
  template <typename Config>
  hf3fs::Result<hf3fs::Void> startKvCache(const Config &config);

  // Per-NUMA executor groups, created last.
  Status addNumaExecutors(const NumaConfig &numaConfig);
};

/// Table handle: the client plus a table name.
class KvCacheLibImplTable final : public KvCacheLibTable {
 public:
  KvCacheLibImplTable(std::shared_ptr<KvCacheLibImplClient> client, std::string name)
      : client_(std::move(client)),
        name_(std::move(name)) {}

  const std::string &name() const override { return name_; }

  std::vector<Result<ReadResponse>> check(const BlobKey *keys, size_t count, uint64_t timeout_us) override {
    return client_->check(name_, keys, count, timeout_us);
  }
  std::vector<Result<ReadResponse>> read(ReadRequest *reqs, size_t count, const ReadOptions &options) override {
    return client_->read(name_, reqs, count, options);
  }
  std::vector<Status> write(WriteRequest *reqs, size_t count, uint64_t timeout_us) override {
    return client_->write(name_, reqs, count, timeout_us);
  }
  std::vector<Status> remove(const BlobKey *keys, size_t count, uint64_t timeout_us) override {
    return client_->remove(name_, keys, count, timeout_us);
  }

 private:
  std::shared_ptr<KvCacheLibImplClient> client_;
  std::string name_;
};

// ============================================================================
// Startup steps
// ============================================================================

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::initAppInfo() {
  // Template rendering context. clusterId is set by startGlobals() once the config is parsed.
  auto hostnameRes = SysResource::hostname(/*physicalMachineName=*/true);
  if (!hostnameRes) {
    XLOGF(ERR, "KvCacheLib: failed to get hostname: {}", hostnameRes.error());
    return makeError(hostnameRes.error());
  }
  appInfo.hostname = std::move(*hostnameRes);
  // In k8s, HOSTNAME is the pod name. Reported to mgmtd in the session description.
  auto podnameRes = SysResource::hostname(/*physicalMachineName=*/false);
  if (!podnameRes) {
    XLOGF(ERR, "KvCacheLib: failed to get podname: {}", podnameRes.error());
    return makeError(podnameRes.error());
  }
  appInfo.podname = std::move(*podnameRes);
  appInfo.pid = SysResource::pid();
  appInfo.releaseVersion = flat::ReleaseVersion::fromVersionInfo();
  return hf3fs::Void{};
}

template <typename Config>
hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::startGlobals(const Config &config) {
  appInfo.clusterId = config.cluster_id();

  logging::initOrDie(logging::generateLogConfig(config.log(), "kvcache_lib"));

  auto ibResult = net::IBManager::start(config.ib_devices());
  if (!ibResult) {
    XLOGF(ERR, "KvCacheLib: IBManager start failed: {}", ibResult.error());
    return makeError(ibResult.error());
  }
  ibStarted = true;

  // Monitor is optional, ignore errors.
  auto monitorResult = monitor::Monitor::start(config.monitor());
  if (monitorResult) {
    monitorStarted = true;
  } else {
    XLOGF(WARN, "KvCacheLib: monitor start failed: {}, continuing without monitor", monitorResult.error());
  }
  return hf3fs::Void{};
}

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::startClients(const net::Client::Config &clientConfig,
                                                              const client::MgmtdClientForClient::Config &mgmtdConfig) {
  auto clients = startMgmtdClients(appInfo.clusterId, clientConfig, mgmtdConfig);
  RETURN_ON_ERROR(clients);
  client = std::move(clients->netClient);
  mgmtdClient = std::move(clients->mgmtdClient);
  return hf3fs::Void{};
}

void KvCacheLibImplClient::startMgmtd(flat::NodeType sessionType) {
  auto clientId = ClientId::random(appInfo.hostname);
  mgmtdClient->setClientSessionPayload({clientId.uuid.toHexString(),
                                        sessionType,
                                        flat::ClientSessionData::create(
                                            /*universalId=*/appInfo.hostname,
                                            /*description=*/fmt::format("kvcache-lib: {}", appInfo.podname),
                                            /*serviceGroups=*/appInfo.serviceGroups,
                                            flat::ReleaseVersion::fromVersionInfo()),
                                        getUserInfo()});

  folly::coro::blockingWait(mgmtdClient->start(&client->tpg().bgThreadPool().randomPick(), /*startBackground=*/false));
}

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::refreshRoutingInfo() {
  auto refreshResult =
      folly::coro::blockingWait(mgmtdClient->refreshRoutingInfo(/*force=*/false, "kvcache_lib_startup"));
  if (!refreshResult) {
    XLOGF(ERR, "KvCacheLib: initial refreshRoutingInfo failed: {}", refreshResult.error());
    return makeError(refreshResult.error());
  }
  return hf3fs::Void{};
}

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::bootstrap(flat::NodeType nodeType) {
  // Destroyed on return, which stops them.
  auto clients = startMgmtdClients(appInfo.clusterId, launcherConfig_->client(), launcherConfig_->mgmtd());
  RETURN_ON_ERROR(clients);
  auto &mgmtd = *clients->mgmtdClient;
  folly::coro::blockingWait(
      mgmtd.start(&clients->netClient->tpg().bgThreadPool().randomPick(), /*startBackground=*/false));
  RETURN_ON_ERROR(loadUniversalTags(mgmtd));
  return fetchRuntimeConfig(mgmtd, nodeType);
}

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::loadUniversalTags(client::MgmtdClientForClient &mgmtd) {
  auto tags = folly::coro::blockingWait(mgmtd.getUniversalTags(appInfo.hostname));
  if (!tags) {
    XLOGF(ERR, "KvCacheLib: get universal tags of {} failed: {}", appInfo.hostname, tags.error());
    return makeError(tags.error());
  }
  appInfo.tags = std::move(*tags);
  return hf3fs::Void{};
}

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::fetchRuntimeConfig(client::MgmtdClientForClient &mgmtd,
                                                                    flat::NodeType nodeType) {
  auto config = folly::coro::blockingWait(mgmtd.getConfig(nodeType, flat::ConfigVersion(0)));
  if (!config) {
    XLOGF(ERR, "KvCacheLib: get {} config failed: {}", toStringView(nodeType), config.error());
    return makeError(config.error());
  }
  auto applied = *config ? runtimeUpdater_->apply((*config)->content, (*config)->genUpdateDesc())
                         : runtimeUpdater_->checkApplied();
  if (!applied) {
    XLOGF(ERR, "KvCacheLib: no valid {} config from mgmtd: {}", toStringView(nodeType), applied.error());
  }
  return applied;
}

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::establishSession() {
  auto sessionResult = establishClientSession(*mgmtdClient);
  if (!sessionResult) {
    XLOGF(ERR, "KvCacheLib: establish client session failed: {}", sessionResult.error());
  }
  return sessionResult;
}

template <typename Config>
hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::startKvCache(const Config &config) {
  numaExecutorConfig_ = &config.numa_executor();
  bindCpuCores_ = config.bind_cpu_cores();
  kvClient = std::make_unique<hf3fs::kvcache::KvCacheClient>(config.kvcache(), config.storage(), *mgmtdClient);
  auto kvStartResult = kvClient->start(&client->tpg().bgThreadPool().randomPick());
  if (!kvStartResult) {
    XLOGF(ERR, "KvCacheLib: KvCacheClient start failed: {}", kvStartResult.error());
  }
  return kvStartResult;
}

// ============================================================================
// KvCacheLibClient::create — config from a local file, polled for hot updates
// ============================================================================

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::initFromFile(const std::string &configPath) {
  RETURN_ON_ERROR(initAppInfo());
  fileReloader_ = std::make_unique<FileConfigReloader>(configPath, appInfo);
  RETURN_ON_ERROR(fileReloader_->load());
  const auto &config = fileReloader_->config();

  RETURN_ON_ERROR(startGlobals(config));
  RETURN_ON_ERROR(startClients(config.client(), config.mgmtd()));
  // No config listener is set, so configs that mgmtd returns to the CLIENT session are ignored, and MgmtdClient
  // background tasks can start right away.
  startMgmtd(flat::NodeType::CLIENT);
  folly::coro::blockingWait(mgmtdClient->startBackgroundTasks());
  RETURN_ON_ERROR(refreshRoutingInfo());
  RETURN_ON_ERROR(establishSession());
  RETURN_ON_ERROR(startKvCache(config));

  backgroundRunner = std::make_unique<BackgroundRunner>(client->tpg().bgThreadPool());
  backgroundRunner->start(
      "ReloadConfig",
      [reloader = fileReloader_.get()]() -> CoTask<void> {
        reloader->reload();
        co_return;
      },
      config.check_config_interval_getter());
  return hf3fs::Void{};
}

Result<std::shared_ptr<KvCacheLibClient>> KvCacheLibClient::create(const std::string &configPath,
                                                                   const std::optional<NumaConfig> &numaConfig) {
  XLOGF(WARN, "KvCacheLib: create() from a local config file is deprecated and meant for debugging only");
  auto self = std::make_shared<KvCacheLibImplClient>();
  if (auto res = self->initFromFile(configPath); !res) return toLibStatus(res.error());
  if (numaConfig) {
    if (auto status = self->addNumaExecutors(*numaConfig); !status.isOK()) return status;
  }
  XLOGF(INFO,
        "KvCacheLib: initialized successfully, config {} (real {})",
        self->fileReloader_->path(),
        self->fileReloader_->realPath());
  return std::shared_ptr<KvCacheLibClient>(std::move(self));
}

// ============================================================================
// KvCacheLibClient::createFromMgmtd — local launcher file + runtime config from mgmtd
// ============================================================================

namespace {

flat::NodeType toNodeType(RuntimeConfigType type) {
  switch (type) {
    case RuntimeConfigType::KVCACHE:
      return flat::NodeType::KVCACHE;
    case RuntimeConfigType::VECACHE:
      return flat::NodeType::VECACHE;
  }
  __builtin_unreachable();
}

}  // namespace

hf3fs::Result<hf3fs::Void> KvCacheLibImplClient::initFromMgmtd(const std::string &launcherPath,
                                                               RuntimeConfigType configType) {
  RETURN_ON_ERROR(initAppInfo());
  launcherConfig_ = std::make_unique<KvCacheLauncherConfig>();
  RETURN_ON_ERROR(loadConfigFile(launcherPath, appInfo, *launcherConfig_));
  RETURN_ON_ERROR(startGlobals(*launcherConfig_));
  auto nodeType = toNodeType(configType);
  runtimeUpdater_ = std::make_unique<RuntimeConfigUpdater>(appInfo, *launcherConfig_);
  RETURN_ON_ERROR(bootstrap(nodeType));

  // Phase two: the long-lived clients use [client] and [mgmtd] of the runtime config, so later versions update them
  // like the other sections. MgmtdClient background tasks start only at the end, see below.
  const auto &config = runtimeUpdater_->config();
  RETURN_ON_ERROR(startClients(config.client(), config.mgmtd()));
  startMgmtd(nodeType);
  RETURN_ON_ERROR(refreshRoutingInfo());
  mgmtdClient->setConfigListener([updater = runtimeUpdater_.get()](const String &content, const String &desc) {
    return updater->apply(content, desc);
  });
  // The first renewal reports config version 0, so mgmtd returns its latest config: the fetched one is acknowledged
  // without being applied again, and a newer one is applied hot.
  RETURN_ON_ERROR(establishSession());

  RETURN_ON_ERROR(startKvCache(config));
  // Background renewals start only now. Until here the config listener ran only within establishSession(),
  // which this thread waited for, so the updater was read without synchronization.
  folly::coro::blockingWait(mgmtdClient->startBackgroundTasks());
  return hf3fs::Void{};
}

Result<std::shared_ptr<KvCacheLibClient>> KvCacheLibClient::createFromMgmtd(
    const std::string &launcherPath,
    RuntimeConfigType configType,
    const std::optional<NumaConfig> &numaConfig) {
  auto self = std::make_shared<KvCacheLibImplClient>();
  if (auto res = self->initFromMgmtd(launcherPath, configType); !res) return toLibStatus(res.error());
  if (numaConfig) {
    if (auto status = self->addNumaExecutors(*numaConfig); !status.isOK()) return status;
  }
  XLOGF(INFO, "KvCacheLib: initialized successfully from mgmtd, launcher config {}", launcherPath);
  return std::shared_ptr<KvCacheLibClient>(std::move(self));
}

// ============================================================================
// NUMA-aware factories — create per-NUMA executor groups
// ============================================================================

Status KvCacheLibImplClient::addNumaExecutors(const NumaConfig &numaConfig) {
  int numaCount = static_cast<int>(numaConfig.numa_cpu_cores.size());
  if (numaCount == 0) {
    XLOGF(ERR, "KvCacheLib: NumaConfig has 0 NUMA nodes");
    return makeInvalidArgStatus("NumaConfig has 0 NUMA nodes");
  }

  if (numa_available() < 0) {
    XLOGF(ERR, "KvCacheLib: NUMA is not available on this system");
    return makeInvalidArgStatus("NUMA is not available on this system");
  }

  bool hasAnyExplicitCores = std::any_of(numaConfig.numa_cpu_cores.begin(),
                                         numaConfig.numa_cpu_cores.end(),
                                         [](const auto &cores) { return !cores.empty(); });
  bool skipEmptyNodes = bindCpuCores_ && hasAnyExplicitCores;
  if (bindCpuCores_ && !hasAnyExplicitCores) {
    XLOGF(WARN,
          "KvCacheLib: bind_cpu_cores is enabled but all {} NUMA nodes have empty cpuCores; falling back to "
          "numa_run_on_node",
          numaCount);
  }

  const auto &numaExecConfig = *numaExecutorConfig_;
  auto threadsPerNode = numaExecConfig.threadCount();
  numaExecutors_.reserve(numaCount);
  activeNumaNodes_.reserve(numaCount);
  for (int i = 0; i < numaCount; ++i) {
    const auto &cpuCores = numaConfig.numa_cpu_cores[i];
    if (skipEmptyNodes && cpuCores.empty()) {
      numaExecutors_.push_back(nullptr);
      continue;
    }

    std::shared_ptr<bitmask> cpuMask;
    if (bindCpuCores_ && !cpuCores.empty()) {
      cpuMask = std::shared_ptr<bitmask>(numa_allocate_cpumask(), numa_bitmask_free);
      bool warnedCrossNuma = false;
      for (int cpu : cpuCores) {
        if (cpu < 0 || static_cast<unsigned long>(cpu) >= cpuMask->size) {
          auto msg = fmt::format("Invalid CPU core {} for NUMA node {} (mask size: {})", cpu, i, cpuMask->size);
          XLOGF(ERR, "KvCacheLib: {}", msg);
          return makeInvalidArgStatus(std::move(msg));
        }
        numa_bitmask_setbit(cpuMask.get(), static_cast<unsigned int>(cpu));
        int cpuNode = numa_node_of_cpu(cpu);
        if (!warnedCrossNuma && cpuNode != i) {
          warnedCrossNuma = true;
          XLOGF(WARN,
                "KvCacheLib: CPU core {} in NumaConfig for NUMA node {} has numa_node_of_cpu={}",
                cpu,
                i,
                cpuNode);
        }
      }
    }
    auto baseFactory = std::make_shared<folly::NamedThreadFactory>(fmt::format("KvNuma{}", i));
    auto initFactory =
        std::make_shared<folly::InitThreadFactory>(std::move(baseFactory), [i, cpuMask = std::move(cpuMask)]() {
          if (cpuMask == nullptr || numa_sched_setaffinity(/*pid=*/0, cpuMask.get()) != 0) {
            if (cpuMask != nullptr) {
              XLOGF(WARN,
                    "KvCacheLib: failed to bind CPUs for NUMA node {}: {}, falling back to numa_run_on_node",
                    i,
                    strerror(errno));
            }
            if (numa_run_on_node(i) != 0) {
              XLOGF(WARN, "KvCacheLib: failed to set CPU affinity to NUMA node {}: {}", i, strerror(errno));
            }
          }
          struct bitmask *nodemask = numa_allocate_nodemask();
          numa_bitmask_setbit(nodemask, i);
          numa_set_membind(nodemask);
          numa_free_nodemask(nodemask);
        });
    numaExecutors_.push_back(
        std::make_unique<CPUExecutorGroup>(fmt::format("KvNuma{}_", i), numaExecConfig, std::move(initFactory)));
    activeNumaNodes_.push_back(i);
  }
  numaNodeCount_ = numaCount;

  XLOGF(INFO,
        "KvCacheLib: created {}/{} active NUMA executor groups, {} threads each (bind_cpu_cores={} + membind)",
        activeNumaNodes_.size(),
        numaCount,
        threadsPerNode,
        bindCpuCores_);
  return Status::ok();
}

// ============================================================================
// Tables
// ============================================================================

Result<std::shared_ptr<KvCacheLibTable>> KvCacheLibImplClient::open_table(const std::string &name) {
  if (stopped_.load()) return shutDownStatus();
  if (auto tableConfig = kvClient->getTableConfig(name); !tableConfig) {
    XLOGF(ERR, "KvCacheLib: cannot open table '{}': {}", name, tableConfig.error());
    return toLibStatus(tableConfig.error());
  }
  return std::shared_ptr<KvCacheLibTable>(std::make_shared<KvCacheLibImplTable>(shared_from_this(), name));
}

// ============================================================================
// check
// ============================================================================

std::vector<Result<ReadResponse>> KvCacheLibImplClient::check(const std::string &table,
                                                              const BlobKey *keys,
                                                              size_t count,
                                                              uint64_t timeout_us) {
  if (stopped_.load()) return std::vector<Result<ReadResponse>>(count, shutDownStatus());

  std::vector<hf3fs::kvcache::KvBlobReadReq> kvReqs;
  kvReqs.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    kvReqs.push_back(toCheckReq(keys[i]));
  }

  auto &exec = pickExec();
  auto results = kvClient->read(table, {kvReqs.data(), kvReqs.size()}, /*metaOnly=*/true, toTimeoutUs(timeout_us))
                     .scheduleOn(&exec)
                     .start()
                     .get();

  std::vector<Result<ReadResponse>> out;
  out.reserve(results.size());
  for (auto &r : results) {
    if (!r) {
      out.push_back(toLibStatus(r.error()));
    } else if (!r->has_value()) {
      out.push_back(
          Status{.code_ = static_cast<int32_t>(StorageClientCode::kChunkNotFound), .message = "blob not found"});
    } else {
      out.push_back(toLibType(std::move(**r)));
    }
  }
  return out;
}

// ============================================================================
// read
// ============================================================================

std::vector<Result<ReadResponse>> KvCacheLibImplClient::read(const std::string &table,
                                                             ReadRequest *reqs,
                                                             size_t count,
                                                             const ReadOptions &options) {
  if (stopped_.load()) {
    return std::vector<Result<ReadResponse>>(count, shutDownStatus());
  }

  bool skipUpdateAccessTs = false;
  switch (options.mode) {
    case ReadMode::NORMAL:
      skipUpdateAccessTs = false;
      break;
    case ReadMode::WITHOUT_TOUCH:
      skipUpdateAccessTs = true;
      break;
  }

  std::vector<Result<ReadResponse>> errOut;
  int batchNuma = validateNumaBatch<Result<ReadResponse>>(
      "read",
      count,
      numaExecutors_,
      // No buffer (zero-length blob) → nullopt, exempt from NUMA validation. A real buffer's
      // numa_node (including -1) is still validated.
      [&](size_t i) -> std::optional<int> {
        return reqs[i].buf ? std::optional<int>(reqs[i].buf->numa_node) : std::nullopt;
      },
      &errOut);
  if (!errOut.empty()) {
    return errOut;
  }

  std::vector<hf3fs::kvcache::KvBlobReadReq> kvReqs;
  kvReqs.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    kvReqs.push_back(toInnerType(reqs[i]));
  }

  auto &exec = (batchNuma >= 0) ? pickExecForNuma(batchNuma) : pickExec();
  auto results = kvClient
                     ->read(table,
                            {kvReqs.data(), kvReqs.size()},
                            /*metaOnly=*/false,
                            toTimeoutUs(options.timeout_us),
                            skipUpdateAccessTs)
                     .scheduleOn(&exec)
                     .start()
                     .get();

  std::vector<Result<ReadResponse>> out;
  out.reserve(results.size());
  for (auto &r : results) {
    if (!r) {
      out.push_back(toLibStatus(r.error()));
    } else if (!r->has_value()) {
      out.push_back(
          Status{.code_ = static_cast<int32_t>(StorageClientCode::kChunkNotFound), .message = "blob not found"});
    } else {
      out.push_back(toLibType(std::move(**r)));
    }
  }
  return out;
}

// ============================================================================
// write
// ============================================================================

std::vector<Status> KvCacheLibImplClient::write(const std::string &table,
                                                WriteRequest *reqs,
                                                size_t count,
                                                uint64_t timeout_us) {
  if (stopped_.load()) return std::vector<Status>(count, shutDownStatus());

  std::vector<Status> errOut;
  int batchNuma = validateNumaBatch<Status>(
      "write",
      count,
      numaExecutors_,
      // No buffer (zero-length blob) → nullopt, exempt from NUMA validation. A real buffer's
      // numa_node (including -1) is still validated.
      [&](size_t i) -> std::optional<int> {
        return reqs[i].buf ? std::optional<int>(reqs[i].buf->numa_node) : std::nullopt;
      },
      &errOut);
  if (!errOut.empty()) {
    return errOut;
  }

  // Convert WriteRequest → KvBlobUpdate.
  std::vector<hf3fs::kvcache::KvBlobUpdate> kvUpdates;
  kvUpdates.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    kvUpdates.push_back(toInnerType(reqs[i]));
  }

  auto &exec = (batchNuma >= 0) ? pickExecForNuma(batchNuma) : pickExec();
  auto innerResults = kvClient->write(table, {kvUpdates.data(), kvUpdates.size()}, toTimeoutUs(timeout_us))
                          .scheduleOn(&exec)
                          .start()
                          .get();

  std::vector<Status> out;
  out.reserve(innerResults.size());
  for (auto &r : innerResults) {
    if (r.hasError()) {
      out.push_back(toLibStatus(r.error()));
    } else {
      out.push_back(Status::ok());
    }
  }
  return out;
}

// ============================================================================
// remove
// ============================================================================

std::vector<Status> KvCacheLibImplClient::remove(const std::string &table,
                                                 const BlobKey *keys,
                                                 size_t count,
                                                 uint64_t timeout_us) {
  if (stopped_.load()) return std::vector<Status>(count, shutDownStatus());

  // Convert BlobKey → KvBlobKey.
  std::vector<hf3fs::kvcache::KvBlobKey> kvKeys;
  kvKeys.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    kvKeys.push_back(toInnerType(keys[i]));
  }

  auto &exec = pickExec();
  auto innerResults =
      kvClient->remove(table, {kvKeys.data(), kvKeys.size()}, toTimeoutUs(timeout_us)).scheduleOn(&exec).start().get();

  std::vector<Status> out;
  out.reserve(innerResults.size());
  for (auto &r : innerResults) {
    if (r.hasError()) {
      out.push_back(toLibStatus(r.error()));
      continue;
    }
    // removedMeta is std::nullopt when the blob didn't exist (force remove is idempotent).
    // Report kChunkNotFound so callers can distinguish "removed" from "was already absent".
    if (!r->removedMeta.has_value()) {
      out.push_back(
          Status{.code_ = static_cast<int32_t>(StorageClientCode::kChunkNotFound), .message = "blob not found"});
      continue;
    }
    out.push_back(Status::ok());
  }
  return out;
}

// ============================================================================
// shutdown
// ============================================================================

void KvCacheLibImplClient::shutdown() {
  // Shutdown order matters — tear down in reverse order of initialization:
  //
  // 1. BackgroundRunner: stop periodic config reload first so it doesn't call
  //    into kvClient or mgmtdClient while they are being torn down.
  //
  // 2. MgmtdClient: stop background renewals and drain in-flight config and
  //    routing callbacks before destroying their consumers. The object is kept
  //    until kvClient has removed its routing listener.
  //
  // 3. KvCacheClient: kvClient->stop() removes the routingInfo listener from
  //    mgmtdClient, then stops the internal txnClient.
  //
  // 4. net::Client / IBManager / Monitor: infrastructure layers, torn down last.
  //
  // Like before tables existed, the caller must not shut down while IO is in flight; IO started later fails.
  if (stopped_.exchange(true)) return;

  if (backgroundRunner) {
    folly::coro::blockingWait(backgroundRunner->stopAll());
    backgroundRunner.reset();
  }
  for (auto &exec : numaExecutors_) {
    if (exec != nullptr) {
      exec->join();
    }
  }
  numaExecutors_.clear();
  activeNumaNodes_.clear();
  numaNodeCount_ = 0;
  if (mgmtdClient) {
    folly::coro::blockingWait(mgmtdClient->stop());
  }
  if (kvClient) {
    kvClient->stop();
    kvClient.reset();
  }
  mgmtdClient.reset();
  if (client) {
    client->stopAndJoin();
    client.reset();
  }
  if (ibStarted) {
    net::IBManager::stop();
    ibStarted = false;
  }
  if (monitorStarted) {
    monitor::Monitor::stop();
    monitorStarted = false;
  }
}

std::string describeErrorCode(int32_t code) { return std::string(StatusCode::toString(code)); }

void init() {
  // Signal handlers are process-wide and belong to the host; like BlobKV and the fuse KV API, do
  // not install folly's fatal signal handlers.
  folly::init(nullptr, nullptr, folly::InitOptions().removeFlags(false).useGFlags(false).fatalSignals(0));
}

HF3FS_KVCACHE_API std::shared_ptr<IoBufHandle> allocateLocal(KvCacheLibClient &client, size_t size, uint8_t **out) {
  using namespace hf3fs::localshm;
  auto path = std::getenv("HF3FS_LOCAL_SHM_FILE");
  if (!out) return {};
  *out = nullptr;
  if (!path || *path != '/' || !size || size > maxBytes) return {};
  std::string target(path);
  struct stat dir{};
  if (lstat(target.substr(0, target.rfind('/')).c_str(), &dir) || !S_ISDIR(dir.st_mode) ||
      dir.st_uid != geteuid() || (dir.st_mode & 077)) return {};
  struct Owned {
    Map mapping;
    std::string published;

    ~Owned() {
      if (published.empty()) return;
      auto h = mapping.header();
      std::fprintf(stderr, "LOCAL_SHM GET=%lu PUT=%lu\n", h->getBytes.load(), h->putBytes.load());
      struct stat st{};
      if (!lstat(published.c_str(), &st) && st.st_dev == mapping.dev && st.st_ino == mapping.ino)
        unlink(published.c_str());
    }
  };
  auto owned = std::make_shared<Owned>();
  std::string tmp = std::string(path) + ".XXXXXX";
  int fd = mkostemp(tmp.data(), O_CLOEXEC);
  if (fd < 0) return {};
  SCOPE_EXIT { close(fd); unlink(tmp.c_str()); };
  struct stat st{};
  if (posix_fallocate(fd, 0, headerBytes + size) || fstat(fd, &st) || !owned->mapping.map(fd, st)) return {};
  auto data = owned->mapping.data();
  auto handle = client.register_io_buf(data, size, 0);
  if (!handle) return {};
  auto desc = handle->rdmaBuf.toRemoteBuf();
  for (int dev = 0; dev < static_cast<int>(net::IBDevice::kMaxDeviceCnt); ++dev) {
    if (auto key = desc.getRkey(dev)) {
      new (owned->mapping.ptr) Header{signature, desc.addr(), size, *key, dev};
      if (link(tmp.c_str(), path)) return {};
      owned->published.swap(target);
      *out = data;
      handle->backing = std::move(owned);
      return handle;
    }
  }
  return {};
}
} // namespace hf3fs::kvcache::lib
