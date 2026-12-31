#pragma once

#include <cstdint>
#include <memory>
#include <mutex>

#include "IMgmtdClientForClient.h"
#include "IMgmtdClientForServer.h"
#include "RoutingInfo.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "stubs/common/IStubFactory.h"
#include "stubs/mgmtd/IMgmtdServiceStub.h"

namespace hf3fs::client {
namespace detail {
// Keeps the heartbeat-failure edge detection and callback delivery deterministic and testable.
// All state is protected by mutex_, while callbacks run without the lock held.
class MgmtdClientHeartbeatMonitor {
 public:
  using Callback = IMgmtdClientForServer::HeartbeatFailureCallback;

  struct CheckResult {
    Duration elapsed;
    bool overdue{false};
    bool firstFailure{false};
    bool failureHandled{false};
  };

  MgmtdClientHeartbeatMonitor();

  void reset(RelativeTime now);
  void setCallback(Callback callback);
  CheckResult check(RelativeTime now, Duration threshold);

 private:
  std::mutex mutex_;
  RelativeTime lastSuccess_;
  bool failureReported_{false};
  bool failureHandled_{false};
  uint64_t generation_{0};
  std::shared_ptr<Callback> callback_;
};
}  // namespace detail

class MgmtdClient {
 public:
  struct Config : public ConfigBase<Config> {
    CONFIG_ITEM(mgmtd_server_addresses, std::vector<net::Address>{});
    CONFIG_ITEM(work_queue_size, 100, ConfigCheckers::checkPositive);
    CONFIG_ITEM(network_type, std::optional<net::Address::Type>{});

    CONFIG_HOT_UPDATED_ITEM(enable_auto_refresh, true);
    CONFIG_HOT_UPDATED_ITEM(auto_refresh_interval, 10_s);
    // When > auto_refresh_interval, consecutive RoutingInfo refresh failures double the
    // refresh interval (exponential backoff) up to this cap; a successful refresh resets
    // it back to auto_refresh_interval. 0 disables backoff (fixed interval).
    CONFIG_HOT_UPDATED_ITEM(auto_refresh_backoff_max_interval, 0_s);
    CONFIG_HOT_UPDATED_ITEM(enable_auto_heartbeat, true);
    CONFIG_HOT_UPDATED_ITEM(auto_heartbeat_interval, 10_s);
    CONFIG_HOT_UPDATED_ITEM(longest_heartbeat_free_interval, 0_s);  // enabled for servers, see MgmtdClientForServer.
    CONFIG_HOT_UPDATED_ITEM(enable_auto_extend_client_session, true);
    CONFIG_HOT_UPDATED_ITEM(auto_extend_client_session_interval, 10_s);
    CONFIG_HOT_UPDATED_ITEM(interval_jitter_ratio, 0.0);
    // If false (default), discard bootstrapping routing info while some nodes are still
    // HEARTBEAT_CONNECTING: such snapshots may contain SERVING targets with a null nodeId
    // (locations are backfilled asynchronously after a new mgmtd lease). The first snapshot
    // is always accepted so a freshly started client is not blocked.
    CONFIG_HOT_UPDATED_ITEM(accept_incomplete_routing_info_during_mgmtd_bootstrapping, false);
    CONFIG_HOT_UPDATED_ITEM(disable_target_timeout, 30_s);
    // Whether an mgmtd RPC timeout closes the underlying transport (IB QP). All mgmtd RPCs are
    // pure two-sided message RPCs, so the default (false) is safe: a late response is simply
    // dropped by the waiter, while the forced closeIB + reconnect amplifies overload on a busy
    // mgmtd (dead-QP async events saturate the event loop, IBConnect storms exhaust accept and
    // processing slots). Dead QPs are still detected via checkConnections() on every timeout.
    // Set to true only to restore the pre-existing close-on-timeout behavior.
    CONFIG_HOT_UPDATED_ITEM(close_transport_on_timeout, false);
    // 0s (default): every refresh asks the primary mgmtd. > 0: the periodic auto refresh first asks
    // a follower mgmtd, with this timeout, and falls back to the primary within the same refresh
    // if the follower does not give a usable answer. A failed attempt then keeps later auto
    // refreshes away from followers for a while: one auto refresh interval, or 30 times what the
    // attempt took, whichever is longer but never more than this timeout (see MgmtdClientCooldown.h).
    // Forced and error-driven refreshes always ask the primary. A follower only answers what the
    // primary has just confirmed (mgmtd::RoutingInfoRelay), so its answer is as fresh as the
    // primary's; it needs routing_info_relay_upstream_timeout > 0 on the mgmtd side.
    CONFIG_HOT_UPDATED_ITEM(routing_info_relay_timeout, 0_s, [](Duration value) { return value >= 0_s; });
    CONFIG_DEPRECATED(use_serialized_routing_info, enable_routing_info_load_balance);
  };

  using MgmtdStub = mgmtd::IMgmtdServiceStub;
  using MgmtdStubFactory = stubs::IStubFactory<MgmtdStub>;
  using RoutingInfoListener = ICommonMgmtdClient::RoutingInfoListener;
  using ConfigListener = IMgmtdClientForServer::ConfigListener;
  using ConfigStatusGetter = IMgmtdClientForServer::ConfigStatusGetter;
  using HeartbeatFailureCallback = IMgmtdClientForServer::HeartbeatFailureCallback;
  using HeartbeatPayload = IMgmtdClientForServer::HeartbeatPayload;
  using ClientSessionPayload = IMgmtdClientForClient::ClientSessionPayload;

  MgmtdClient(String clusterId, std::unique_ptr<MgmtdStubFactory> stubFactory, const Config &config);
  ~MgmtdClient();

  // backgroundExecutor == nullptr means using the current executor
  CoTask<void> start(folly::Executor *backgroundExecutor = nullptr, bool startBackground = true);

  CoTask<void> startBackgroundTasks();

  CoTask<void> stop();

  std::shared_ptr<RoutingInfo> getRoutingInfo();

  const String &clusterId() const;

  // `reason` is recorded to the MgmtdClient.RefreshRoutingInfoCount metric (as the "instance"
  // tag) so operators can attribute GetRoutingInfo traffic to its trigger.
  CoTryTask<void> refreshRoutingInfo(bool force, std::string_view reason = "manual", bool async = false);
  Result<Void> triggerRoutingInfoRefresh(std::string_view reason);

  // Test-only: the refresh the AutoRefresh task runs, the only one that may ask a follower mgmtd.
  CoTryTask<void> autoRefreshRoutingInfoForTest();

  // Test-only: the cooldown a failed follower attempt starts. `short` is what a quick refusal or a
  // broken world waits; `cap` is the most a slow refusal (not a broken world) waits. Defaults: the
  // auto refresh interval, and max(that, min(5 minutes, the relay timeout)). The first form sets both.
  void setRoutingInfoRelayCooldownForTest(Duration shortCooldown);
  void setRoutingInfoRelayCooldownForTest(Duration shortCooldown, Duration cap);
  // Test-only: the +-ratio applied to every cooldown value (0.2 by default).
  void setRoutingInfoRelayJitterForTest(double ratio);

  CoTryTask<mgmtd::HeartbeatRsp> heartbeat();

  CoTryTask<mgmtd::ValidateStorageAdminRsp> validateStorageAdmin(flat::UserInfo userInfo, Duration timeout);

  Result<Void> triggerHeartbeat();

  void setAppInfoForHeartbeat(flat::AppInfo info);

  bool addRoutingInfoListener(String name, RoutingInfoListener listener);

  bool removeRoutingInfoListener(std::string_view name);

  void setServerConfigListener(ConfigListener listener);

  void setServerConfigStatusGetter(ConfigStatusGetter getter);

  void setHeartbeatFailureCallback(HeartbeatFailureCallback callback);

  void setClientConfigListener(ConfigListener listener);

  void updateHeartbeatPayload(HeartbeatPayload payload);

  CoTryTask<mgmtd::SetChainsRsp> setChains(const flat::UserInfo &userInfo,
                                           const std::vector<flat::ChainSetting> &chains);

  CoTryTask<mgmtd::SetChainTableRsp> setChainTable(const flat::UserInfo &userInfo,
                                                   flat::ChainTableId tableId,
                                                   const std::vector<flat::ChainId> &chains,
                                                   const String &desc);

  void setClientSessionPayload(ClientSessionPayload payload);

  CoTryTask<void> extendClientSession();

  CoTryTask<mgmtd::ListClientSessionsRsp> listClientSessions(bool onlyHeartbeats = false);

  CoTryTask<flat::ConfigVersion> setConfig(const flat::UserInfo &userInfo,
                                           flat::NodeType nodeType,
                                           const String &content,
                                           const String &desc);

  CoTryTask<std::optional<flat::ConfigInfo>> getConfig(flat::NodeType nodeType,
                                                       flat::ConfigVersion version,
                                                       bool exactVersion = false);

  CoTryTask<RHStringHashMap<flat::ConfigVersion>> getConfigVersions();

  CoTryTask<void> enableNode(const flat::UserInfo &userInfo, flat::NodeId nodeId);

  CoTryTask<void> disableNode(const flat::UserInfo &userInfo, flat::NodeId nodeId);

  CoTryTask<void> registerNode(const flat::UserInfo &userInfo, flat::NodeId nodeId, flat::NodeType type);

  CoTryTask<void> unregisterNode(const flat::UserInfo &userInfo, flat::NodeId nodeId);

  CoTryTask<flat::NodeInfo> setNodeTags(const flat::UserInfo &userInfo,
                                        flat::NodeId nodeId,
                                        const std::vector<flat::TagPair> &tags,
                                        flat::SetTagMode mode);

  CoTryTask<std::vector<flat::TagPair>> setUniversalTags(const flat::UserInfo &userInfo,
                                                         const String &universalId,
                                                         const std::vector<flat::TagPair> &tags,
                                                         flat::SetTagMode mode);

  CoTryTask<std::vector<flat::TagPair>> getUniversalTags(const String &universalId);

  CoTryTask<std::vector<mgmtd::UniversalTagsEntry>> listUniversalTags(const String &prefix);

  CoTryTask<mgmtd::GetClientSessionRsp> getClientSession(const String &clientId);

  CoTryTask<flat::ChainInfo> rotateLastSrv(const flat::UserInfo &userInfo, flat::ChainId chainId);

  CoTryTask<flat::ChainInfo> rotateLastSrv(const flat::UserInfo &userInfo,
                                           flat::ChainId chainId,
                                           const std::optional<flat::TargetId> &first);

  CoTryTask<flat::ChainInfo> rotateAsPreferredOrder(const flat::UserInfo &userInfo, flat::ChainId chainId);

  CoTryTask<flat::ChainInfo> setPreferredTargetOrder(const flat::UserInfo &userInfo,
                                                     flat::ChainId chainId,
                                                     const std::vector<flat::TargetId> &preferredTargetOrder);

  CoTryTask<mgmtd::ListOrphanTargetsRsp> listOrphanTargets();

  CoTryTask<flat::ChainInfo> updateChain(const flat::UserInfo &userInfo,
                                         flat::ChainId cid,
                                         flat::TargetId tid,
                                         mgmtd::UpdateChainReq::Mode mode);

  CoTryTask<void> removeChain(const flat::UserInfo &userInfo, flat::ChainId chainId);

  CoTryTask<void> addCrEcMapping(const flat::UserInfo &userInfo, const flat::CrEcMappingInfo &info);

  CoTryTask<void> removeCrEcMapping(const flat::UserInfo &userInfo, flat::CrEcMappingId mappingId);

  CoTryTask<void> updateCrEcMapping(const flat::UserInfo &userInfo,
                                    flat::CrEcMappingId mappingId,
                                    flat::ChainTableVersion crChainTableVersion,
                                    flat::ChainTableVersion ecChainTableVersion);

  CoTryTask<void> disableTarget(const flat::UserInfo &userInfo, const flat::TargetId targetId);

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};
}  // namespace hf3fs::client
