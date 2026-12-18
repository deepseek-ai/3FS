#pragma once

#include <atomic>
#include <cstdint>
#include <folly/IPAddressV4.h>
#include <folly/Synchronized.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"

namespace hf3fs::net {

enum class AccessLevel : uint8_t { kAdmin, kRW, kRO, kDenied };

// Which peer IP(s) an RDMA connection is checked against the whitelist with. A peer
// has up to two IPs: the TCP control-plane IP that set up the connection, and the
// data-plane IP extracted from its RoCE GID (absent on plain TCP transports, IB link
// layers, and non-IPv4-mapped GIDs; when absent every mode falls back to TCP-only).
enum class AclIpMode : uint8_t {
  TCP,  // only the TCP control-plane peer IP (default)
  GID,  // only the GID-derived data-plane IP (TCP IP when the GID IP is absent)
  ANY,  // check both, grant the higher of the two access levels
  ALL,  // check both, grant the lower of the two access levels (strictest)
};

// Per-peer-IP whitelist access control. The whitelist is a node-local TOML file
// (admin / ro / rw subnet lists) distributed to nodes by the administrator. It is loaded
// eagerly at startup (Processor::start) and re-read and validated every
// reload_interval by a ServiceGroup background coroutine; the request path only
// reads the current snapshot and never touches the filesystem.
//
// Whitelist file format (TOML, # comments allowed):
//
//   # /etc/hf3fs/access_control.toml
//   admin = ["192.0.2.0/24"]    # 3fs servers + admin hosts (full access, incl. admin methods)
//   ro    = ["198.51.100.0/24"] # read-only clients
//   rw    = ["203.0.113.0/24"]  # read-write clients
//
// Each entry is a CIDR subnet "a.b.c.d/mask"; a bare "a.b.c.d" matches exactly
// /32. Only the three keys above are accepted — any other top-level key fails the
// load (a typo like "admn" would otherwise silently publish an empty admin list).
// All 3fs server nodes must be listed in admin: server-internal traffic
// includes admin methods (e.g. storage-to-storage offlineTarget on fatal sync
// events), so a server left in rw only would get its node-to-node RPC blocked.
// Match order: admin (hit = full access) -> rw (hit = read-write) -> ro (hit =
// read-only) -> default deny. A UNIX domain socket peer has no IP and is matched
// as 0.0.0.0 (see TcpSocket), so local UDS clients need an explicit 0.0.0.0/32
// entry in the appropriate list to pass an enabled whitelist.
//
// An RDMA peer can present two IPs: the TCP control-plane IP that set up the
// connection, and the data-plane IP carried in its RoCE GID (a multi-NIC client may
// connect from a NIC different from the one doing RDMA). The ip_mode config picks
// which one(s) to match — see AclIpMode; the default TCP uses the socket peer IP.
// The GID is reported by the peer during negotiation, not an authenticated identity;
// GID/ANY can grant privileges based on that claim and require a trusted network.
// Connection setup itself (IBConnect, running over the TCP control plane where no GID is
// available yet) bypasses the whitelist (`kAccessControl = false`, see serde
// Service.h), so a peer whitelisted only by its GID IP can still establish the RDMA
// connection; every RPC on the established connection is then checked as above.
//
// When not configured (enable=false or file empty) everything is kAdmin, so existing
// deployments are unaffected. When enable=true but the file is missing / fails to
// parse, it fails closed (returns kDenied) so "whitelist configured but not
// protecting" cannot silently happen. Deployment flow: distribute the file first,
// then flip enable=true. enable and file are hot-updatable, so a running service can
// be brought under (or released from) access control without a restart: a config hot
// update triggers an immediate reload via the config callback, and the background
// task keeps re-checking every reload_interval. The instant between "enable becomes
// visible" and "the triggered reload publishes the first snapshot" fails closed —
// negligible in practice, and it can never fail open.
//
// The per-peer decision is cached on each Transport (packed with cacheKey(), see
// Processor::peerAccessLevel), so steady-state requests cost one atomic load; any
// snapshot change or ip_mode change alters the key and invalidates every cached
// entry by mismatch.
//
// Updating the whitelist: once a snapshot is loaded, a later broken update keeps the
// last good snapshot, so running traffic is not disturbed. "Broken" covers read
// failure (file deleted), TOML syntax errors, AND semantic errors — an unknown
// top-level key, a key that is not an array, a non-string entry, or an entry that is
// not a valid IPv4 CIDR fails the whole load (strict parsing; a lenient skip would
// silently shrink the whitelist on a typo and could cut off server-internal traffic).
// Unchanged parsed rules and file path retain the snapshot and cache key. Every
// published snapshot logs its version, path and before/after rules at INFO level;
// whitespace and comments alone do not cause a new version or a change log.
// Still update the file atomically (write to a temp file, then rename) — a
// half-written file whose prefix happens to be fully valid would be applied as-is.
class AccessControlList {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(enable, false);            // master switch, off by default
    CONFIG_HOT_UPDATED_ITEM(file, std::string{});      // whitelist TOML path, empty = disabled
    CONFIG_HOT_UPDATED_ITEM(ip_mode, AclIpMode::TCP);  // which peer IP(s) to match, see AclIpMode
    // Background read and validation period. Do NOT hot-update to 0: BackgroundRunner
    // treats a zero interval as "run once and exit", permanently stopping the reload.
    CONFIG_HOT_UPDATED_ITEM(reload_interval, 5_s);
  };

  explicit AccessControlList(const Config &config)
      : config_(config),
        // Reload immediately on a config hot update, so flipping enable / changing the
        // whitelist path takes effect without waiting for the next background round.
        guard_(config.addCallbackGuard([this] {
          auto result = reload();
          XLOGF_IF(ERR, result.hasError(), "AccessControlList reload on config update failed: {}", result.error());
        })) {}

  bool enabled() const { return config_.enable() && !config_.file().empty(); }

  // Query the access level of a peer IP. Not configured -> kAdmin (allow all);
  // when enabled, match admin -> rw -> ro -> kDenied.
  AccessLevel allowed(const folly::IPAddressV4 &ip) const;

  // Query the access level of a peer with both its TCP control-plane IP and its
  // (optional) RoCE-GID-derived data-plane IP, combined according to ip_mode.
  // When gidIP is absent, every mode degenerates to allowed(tcpIP).
  AccessLevel allowed(const folly::IPAddressV4 &tcpIP, const std::optional<folly::IPAddressV4> &gidIP) const;

  // Read and validate the whitelist regardless of timestamps; publish only if the
  // parsed rules or configured path changed. Called
  // eagerly by Processor::start so requests arriving right after startup never race
  // with a first load (a null snapshot fails closed), periodically by a ServiceGroup
  // background task, and immediately on a config hot update (see the constructor).
  // Thread-safe against concurrent allowed() readers; concurrent reload() calls are
  // serialized so a slow reload of the old path can never overwrite a snapshot of a
  // newer path published meanwhile.
  Result<Void> reload() const;

  // Key for per-transport caching of the access decision: (snapshot version << 16) |
  // (ip_mode << 8); the low 8 bits are left for the cached AccessLevel. Every
  // successful snapshot swap bumps the version and every ip_mode change alters the
  // key, so stale cached entries never match. The version starts at 1, so a packed
  // (key | level) value is never 0 — 0 always means "empty cache slot".
  uint64_t cacheKey() const {
    return (version_.load(std::memory_order_acquire) << 16) | (uint64_t(config_.ip_mode()) << 8);
  }

  struct MatchInfo {
    AccessLevel level = AccessLevel::kDenied;
    std::string rule;  // e.g. rw[1]=203.0.113.0/24, using a 1-based array index
  };
  struct Explanation {
    AccessLevel level = AccessLevel::kDenied;
    MatchInfo tcp;
    std::optional<MatchInfo> gid;
    AclIpMode mode = AclIpMode::TCP;
    bool enabled = false;
    bool loaded = false;
    std::string file;
    uint64_t version = 0;
  };
  // Diagnostic only: all matches use the same active snapshot, including when a
  // malformed file update has left the last good snapshot in use.
  Explanation explain(const folly::IPAddressV4 &tcpIP,
                      const std::optional<folly::IPAddressV4> &gidIP = std::nullopt) const;

  // Report active CIDR rule counts, tagged by service group and rule type.
  // active=false clears the values when the service group stops.
  void reportMetrics(const std::string &instance, bool active = true) const;

  size_t roCount() const;
  size_t rwCount() const;
  size_t adminCount() const;

 private:
  struct Snapshot {
    std::vector<folly::CIDRNetworkV4> ro;     // read-only subnets
    std::vector<folly::CIDRNetworkV4> rw;     // read-write subnets
    std::vector<folly::CIDRNetworkV4> admin;  // full-access subnets (servers + ops)
    std::string file;                         // whitelist path at load time
    uint64_t version = 0;                     // process-local published snapshot version
  };
  Result<std::shared_ptr<const Snapshot>> load(const std::string &file, uint64_t version) const;  // parse TOML
  // Match one IP against one snapshot. Both IPs of a dual-IP peer must be matched
  // against the SAME snapshot (see allowed(tcpIP, gidIP)).
  static AccessLevel match(const Snapshot &snap, const folly::IPAddressV4 &ip, std::string *rule = nullptr);

  const Config &config_;
  std::unique_ptr<ConfigCallbackGuard> guard_;  // reload-on-config-update callback
  mutable std::mutex reloadMutex_;              // serializes reload(), see its comment
  mutable folly::Synchronized<std::shared_ptr<const Snapshot>> snap_;
  mutable std::atomic<uint64_t> version_{1};  // bumped on every snapshot swap
};

}  // namespace hf3fs::net
