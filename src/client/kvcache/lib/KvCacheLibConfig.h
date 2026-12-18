#pragma once

#include <folly/Synchronized.h>

#include "client/kvcache/KvCacheClient.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/AppInfo.h"
#include "common/logging/LogConfig.h"
#include "common/monitor/Monitor.h"
#include "common/net/Client.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"

namespace hf3fs::kvcache::lib {

/// Config of KvCacheLibClient::create(), all sections in one local file.
/// A new top-level item or section must also be added to KvCacheLauncherConfig (needed to reach mgmtd)
/// and/or KvCacheRuntimeConfig (used by the long-lived components); a test checks this split.
class KvCacheLibConfig : public ConfigBase<KvCacheLibConfig> {
 public:
  /// cluster_id for mgmtd
  CONFIG_ITEM(cluster_id, std::string(""));

  /// Interval for checking config file changes. 0 means disabled.
  CONFIG_HOT_UPDATED_ITEM(check_config_interval, 60_s);

  CONFIG_OBJ(ib_devices, net::IBDevice::Config);

  CONFIG_OBJ(client, net::Client::Config);

  CONFIG_OBJ(mgmtd, client::MgmtdClientForClient::Config);

  CONFIG_OBJ(kvcache, hf3fs::kvcache::KvCacheClientConfig);

  CONFIG_OBJ(storage, storage::client::StorageClient::Config);

  CONFIG_OBJ(log, logging::LogConfig);

  CONFIG_OBJ(monitor, monitor::Monitor::Config);

  /// NUMA executor configuration (threadCount, strategy per NUMA node).
  CONFIG_OBJ(numa_executor, CPUExecutorGroup::Config);

  /// Bind KvNuma executor threads to NumaConfig::numa_cpu_cores instead of numa_run_on_node().
  CONFIG_ITEM(bind_cpu_cores, false);
};

/// Local launcher file for KvCacheLibClient::createFromMgmtd(): everything needed to reach mgmtd.
/// Read once at startup. Its [client] and [mgmtd] build the bootstrap clients that fetch the runtime config, and
/// are the base of the same sections of KvCacheRuntimeConfig.
class KvCacheLauncherConfig : public ConfigBase<KvCacheLauncherConfig> {
 public:
  CONFIG_ITEM(cluster_id, std::string(""));

  CONFIG_OBJ(ib_devices, net::IBDevice::Config);

  CONFIG_OBJ(client, net::Client::Config);

  CONFIG_OBJ(mgmtd, client::MgmtdClientForClient::Config);

  CONFIG_OBJ(log, logging::LogConfig);

  CONFIG_OBJ(monitor, monitor::Monitor::Config);

 public:
  // Runtime config updates arrive through periodic client session renewals, and a client session must not
  // enable the server heartbeat watchdog.
  hf3fs::Result<hf3fs::Void> overallValidate() const override;
};

/// Runtime config published in mgmtd (KVCACHE or VECACHE), used by KvCacheLibClient::createFromMgmtd(). Updates
/// are validated and applied by ConfigBase, like the local file of create(). Its consumers are created after the
/// initial config is applied, so that one may set cold fields; later updates are hot.
/// The top-level [app] table of a published config is not part of it, see splitRuntimeConfig().
///
/// Compared with KvCacheLibConfig of create(), it lacks cluster_id, ib_devices, log and monitor, which stay in the
/// launcher file, and check_config_interval, as there is no file to poll. [client] and [mgmtd] start from the
/// launcher's values (see RuntimeConfigUpdater), so a published config only sets what differs, and should not set
/// mgmtd.mgmtd_server_addresses.
class KvCacheRuntimeConfig : public ConfigBase<KvCacheRuntimeConfig> {
 public:
  /// net::Client of the long-lived MgmtdClient. The data path uses storage.net_client.
  CONFIG_OBJ(client, net::Client::Config);

  CONFIG_OBJ(mgmtd, client::MgmtdClientForClient::Config);

  CONFIG_OBJ(kvcache, hf3fs::kvcache::KvCacheClientConfig);

  CONFIG_OBJ(storage, storage::client::StorageClient::Config);

  /// NUMA executor configuration (threadCount, strategy per NUMA node).
  CONFIG_OBJ(numa_executor, CPUExecutorGroup::Config);

  /// Bind KvNuma executor threads to NumaConfig::numa_cpu_cores instead of numa_run_on_node().
  CONFIG_ITEM(bind_cpu_cores, false);

 public:
  // Same check as KvCacheLauncherConfig: a version that would stop session renewals, and with them all later
  // versions, is rejected.
  hf3fs::Result<hf3fs::Void> overallValidate() const override;
};

/// A rendered runtime config split into the KvCacheRuntimeConfig part and the top-level [app] table, which
/// belongs to the application and is passed through without being interpreted.
struct SplitRuntimeConfig {
  std::string runtime;
  /// The [app] table as TOML, with its keys at the top level. Empty if there is no [app].
  std::string app;
};

hf3fs::Result<SplitRuntimeConfig> splitRuntimeConfig(std::string_view rendered);

/// createFromMgmtd(): KvCacheRuntimeConfig updated from the configs mgmtd returns with session renewals.
/// [client] and [mgmtd] start as copies of the launcher's. Like any key, one that a later version no longer sets
/// keeps its last value, not the launcher's, until restart.
/// The first config is applied with cold semantics because its consumers do not exist yet; later ones are hot.
/// apply() is not thread-safe: MgmtdClient runs it serially, and createFromMgmtd() calls config() and
/// checkApplied() only before MgmtdClient's background renewals start. appConfig() is thread-safe.
class RuntimeConfigUpdater {
 public:
  RuntimeConfigUpdater(const flat::AppInfo &appInfo, const KvCacheLauncherConfig &launcher);

  const KvCacheRuntimeConfig &config() const { return config_; }

  /// The [app] table of the last applied config, see SplitRuntimeConfig::app.
  std::string appConfig() const { return *appConfig_.rlock(); }

  /// Whether a config has been applied; otherwise the error of the last attempt, or "not published".
  hf3fs::Result<hf3fs::Void> checkApplied() const;

  /// Config listener. Applied cold until one config succeeds, hot afterwards. [app] is replaced only together with
  /// a successful update of the rest. A failure keeps the previous config and, like FUSE, MgmtdClient does not
  /// acknowledge the version. Content identical to the applied one succeeds without being applied again, and
  /// content that already failed is not revalidated.
  hf3fs::Result<hf3fs::Void> apply(const String &content, const String &desc);

 private:
  const flat::AppInfo &appInfo_;
  bool applied_ = false;
  std::string lastAppliedContent_;
  std::string lastFailedContent_;
  hf3fs::Status lastError_ = hf3fs::Status::OK;
  KvCacheRuntimeConfig config_;
  folly::Synchronized<std::string> appConfig_;
};

}  // namespace hf3fs::kvcache::lib
