#pragma once

#include "common/kv/TransactionRetry.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "core/user/UserCache.h"

namespace hf3fs::mgmtd {
struct MgmtdConfig : ConfigBase<MgmtdConfig> {
  CONFIG_HOT_UPDATED_ITEM(lease_length, 60_s);
  CONFIG_HOT_UPDATED_ITEM(extend_lease_interval, 10_s);
  // If true, this node will not acquire or extend the lease and only acts as a follower.
  // Hot-updatable: setting to true at runtime causes the node to release its lease within one cycle.
  CONFIG_HOT_UPDATED_ITEM(standby_mode, false);
  CONFIG_HOT_UPDATED_ITEM(suspicious_lease_interval, 20_s);
  CONFIG_HOT_UPDATED_ITEM(heartbeat_timestamp_valid_window, 30_s);
  CONFIG_HOT_UPDATED_ITEM(allow_heartbeat_from_unregistered, false);
  CONFIG_HOT_UPDATED_ITEM(check_status_interval, 10_s);
  CONFIG_HOT_UPDATED_ITEM(heartbeat_fail_interval, 60_s);
  CONFIG_HOT_UPDATED_ITEM(new_chain_bootstrap_interval, 2_min);
  CONFIG_HOT_UPDATED_ITEM(send_heartbeat, true);
  CONFIG_HOT_UPDATED_ITEM(send_heartbeat_interval, 10_s);
  CONFIG_HOT_UPDATED_ITEM(send_heartbeat_timeout, 10_s);
  // Whether a timeout on an mgmtd-to-mgmtd RPC (follower heartbeat to the primary) closes the
  // underlying transport (IB QP). These are pure two-sided message RPCs, so the default (false)
  // is safe and avoids IBConnect reconnect storms against a busy primary; dead QPs are still
  // detected via checkConnections() on every timeout. Mirrors
  // MgmtdClient::Config::close_transport_on_timeout on the client side.
  CONFIG_HOT_UPDATED_ITEM(close_transport_on_timeout, false);
  CONFIG_HOT_UPDATED_ITEM(client_session_timeout, 20_min);
  CONFIG_HOT_UPDATED_ITEM(bootstrapping_length, 2_min);
  CONFIG_HOT_UPDATED_ITEM(update_chains_interval, 1_s);
  CONFIG_HOT_UPDATED_ITEM(validate_lease_on_write, true);
  CONFIG_HOT_UPDATED_ITEM(bump_routing_info_version_interval, 5_s);
  // deprecated
  CONFIG_HOT_UPDATED_ITEM(heartbeat_ignore_unknown_targets, false);
  CONFIG_HOT_UPDATED_ITEM(heartbeat_ignore_stale_targets, true);
  CONFIG_HOT_UPDATED_ITEM(retry_times_on_txn_errors, -1);  // -1 means infitely retry, 0 means no retry
  CONFIG_HOT_UPDATED_ITEM(update_metrics_interval, 1_s);
  CONFIG_HOT_UPDATED_ITEM(target_info_persist_interval, 1_s);
  CONFIG_HOT_UPDATED_ITEM(target_info_persist_batch, 1000);
  CONFIG_HOT_UPDATED_ITEM(target_info_load_interval, 1_s);
  CONFIG_HOT_UPDATED_ITEM(try_adjust_target_order_as_preferred, false);
  CONFIG_HOT_UPDATED_ITEM(extend_lease_check_release_version, true);
  CONFIG_HOT_UPDATED_ITEM(authenticate, false);
  // Upper bound for one storage administrator validation, including transaction retries. Each
  // retry resets the read-only transaction so the user record is always read at a fresh version.
  // The bound must stay below the caller's per-attempt response budget (storage's default 5s
  // budget is split into ~2.5s), so mgmtd returns its own error before the caller gives up and a
  // stuck read or retry loop cannot keep the request slot past that point.
  CONFIG_HOT_UPDATED_ITEM(storage_admin_validation_timeout, 2_s, [](Duration value) {
    return value > Duration::zero();
  });
  CONFIG_OBJ(retry_transaction, kv::TransactionRetry);
  CONFIG_OBJ(user_cache, core::UserCache::Config);
  CONFIG_HOT_UPDATED_ITEM(enable_routinginfo_cache, true);
  // Max age of a cached routing info that may be served to a force-refresh request
  // (routingInfoVersion == 0). The cache always holds the latest routing info, so serving a recent
  // cached copy to force refresh avoids rebuilding/re-serializing the routing info on every
  // cold-start / reconnect / leader-switch burst, while bounding staleness of the baked-in hot
  // fields (heartbeat ts / usedSize). Set to 0s to disable (always rebuild for force refresh).
  CONFIG_HOT_UPDATED_ITEM(force_refresh_routinginfo_cache_max_age, 10_s);
  CONFIG_HOT_UPDATED_ITEM(only_accept_client_uuid, false);

  CONFIG_HOT_UPDATED_ITEM(update_chains_batch, 16384u);
  CONFIG_HOT_UPDATED_ITEM(compress_chain_table, false);
  CONFIG_HOT_UPDATED_ITEM(compress_chain_table_min_size, 1000000u);
  CONFIG_OBJ(coroutines_pool_heartbeat, DynamicCoroutinesPool::Config);
  // Dedicated pool for GetRoutingInfo.  It is the most expensive RPC (deep
  // copy / serialization of the whole routing info), and after a mass
  // reconnect a thundering herd of them can otherwise occupy the entire
  // processor budget and starve all other requests.  The bounded pool caps
  // their concurrency; the excess is refused quickly.
  CONFIG_OBJ(coroutines_pool_routing_info, DynamicCoroutinesPool::Config);
  // 0s (default): a follower answers GetRoutingInfo with kNotPrimary. > 0: a follower answers the
  // requests that allow it (GetRoutingInfoReq::allowFollower) after the primary has confirmed the
  // version the follower holds; the value is the timeout of that confirmation RPC, which fetches
  // the whole routing info from the primary when the version has changed. See RoutingInfoRelay.
  CONFIG_HOT_UPDATED_ITEM(routing_info_relay_upstream_timeout, 0_s, [](Duration value) { return value >= 0_s; });
  CONFIG_DEPRECATED(enable_follower_routing_info_serving,
                    follower_routing_info_sync_interval,
                    follower_routing_info_max_staleness);
};
}  // namespace hf3fs::mgmtd
