#include "common/net/AccessControlList.h"

#include <algorithm>
#include <exception>
#include <fmt/ranges.h>
#include <folly/IPAddress.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Toml.hpp"

namespace hf3fs::net {

namespace {
monitor::ValueRecorder aclRules("common.net.acl.rules", std::nullopt, false /* resetWhenCollect */);
}  // namespace

AccessLevel AccessControlList::match(const Snapshot &snap, const folly::IPAddressV4 &ip, std::string *rule) {
  auto check = [&](const auto &subnets, const char *key) {
    for (size_t i = 0; i < subnets.size(); ++i) {
      const auto &[addr, mask] = subnets[i];
      if (ip.inSubnet(addr, mask)) {
        if (rule) {
          *rule = fmt::format("{}[{}]={}/{}", key, i + 1, addr.str(), mask);
        }
        return true;
      }
    }
    return false;
  };
  if (check(snap.admin, "admin")) return AccessLevel::kAdmin;
  if (check(snap.rw, "rw")) return AccessLevel::kRW;
  if (check(snap.ro, "ro")) return AccessLevel::kRO;
  return AccessLevel::kDenied;
}

AccessControlList::Explanation AccessControlList::explain(const folly::IPAddressV4 &tcpIP,
                                                          const std::optional<folly::IPAddressV4> &gidIP) const {
  Explanation result;
  result.mode = config_.ip_mode();
  result.enabled = enabled();
  auto snap = *snap_.rlock();
  result.loaded = bool(snap);
  if (snap) {
    result.file = snap->file;
    result.version = snap->version;
  }
  auto describe = [&](const auto &ip) {
    MatchInfo info;
    if (!result.enabled) {
      info.level = AccessLevel::kAdmin;
      info.rule = "ACL disabled (enable=false or empty file)";
    } else if (!snap) {
      info.rule = "no valid snapshot (fail closed)";
    } else {
      info.level = match(*snap, ip, &info.rule);
      if (info.rule.empty()) info.rule = "no matching rule (default deny)";
    }
    return info;
  };
  result.tcp = describe(tcpIP);
  result.level = result.tcp.level;
  if (gidIP) {
    result.gid = describe(*gidIP);
    switch (result.mode) {
      case AclIpMode::TCP:
        break;
      case AclIpMode::GID:
        result.level = result.gid->level;
        break;
      case AclIpMode::ANY:
        result.level = std::min(result.level, result.gid->level);
        break;
      case AclIpMode::ALL:
      default:
        result.level = std::max(result.level, result.gid->level);
        break;
    }
  }
  return result;
}

AccessLevel AccessControlList::allowed(const folly::IPAddressV4 &ip) const {
  if (!enabled()) {
    return AccessLevel::kAdmin;  // not configured = allow all, existing deployments unaffected
  }
  auto snap = *snap_.rlock();
  if (!snap) {
    // fail-closed: enabled but never successfully loaded (file missing / parse error)
    return AccessLevel::kDenied;
  }
  return match(*snap, ip);
}

AccessLevel AccessControlList::allowed(const folly::IPAddressV4 &tcpIP,
                                       const std::optional<folly::IPAddressV4> &gidIP) const {
  auto mode = config_.ip_mode();
  if (!gidIP.has_value() || mode == AclIpMode::TCP) {
    return allowed(tcpIP);
  }
  if (!enabled()) {
    return AccessLevel::kAdmin;
  }
  // Both IPs MUST be matched against the same snapshot. Two independent allowed()
  // calls racing a reload could each read a different whitelist, combining e.g. an
  // old list that only grants the TCP IP with a new one that only grants the GID IP
  // into an ALL-mode grant that neither complete list would give.
  auto snap = *snap_.rlock();
  if (!snap) {
    return AccessLevel::kDenied;
  }
  switch (mode) {
    case AclIpMode::GID:
      return match(*snap, *gidIP);
    case AclIpMode::ANY:
      // AccessLevel is ordered from most to least privileged (kAdmin < ... < kDenied),
      // so min = higher access level, max = lower access level.
      return std::min(match(*snap, tcpIP), match(*snap, *gidIP));
    case AclIpMode::ALL:
    default:
      return std::max(match(*snap, tcpIP), match(*snap, *gidIP));
  }
}

Result<Void> AccessControlList::reload() const {
  // Serialize background reloads and config callbacks. Read the path under the
  // lock so a late reload cannot publish an older configured path.
  std::lock_guard lock(reloadMutex_);
  if (!enabled()) {
    return Void{};
  }
  const auto file = config_.file();
  const auto previous = *snap_.rlock();
  const auto nextVersion = version_.load(std::memory_order_acquire) + 1;
  // Always read and validate the file: timestamps can be unchanged across writes.
  auto loaded = load(file, nextVersion);
  if (loaded.hasError()) {
    // Keep the last good snapshot, or keep denying if none has ever been loaded.
    return makeError(std::move(loaded.error()));
  }
  const auto &next = *loaded;
  if (previous && previous->file == next->file && previous->ro == next->ro && previous->rw == next->rw &&
      previous->admin == next->admin) {
    return Void{};
  }
  *snap_.wlock() = next;
  // Bump AFTER publication so transports observing the new key see the new rules.
  version_.store(nextVersion, std::memory_order_release);

  auto describe = [](const std::vector<folly::CIDRNetworkV4> &subnets) {
    std::vector<std::string> rules;
    rules.reserve(subnets.size());
    for (const auto &[ip, mask] : subnets) {
      rules.push_back(fmt::format("{}/{}", ip.str(), mask));
    }
    return fmt::format("[{}]", fmt::join(rules, ", "));
  };
  const Snapshot empty;
  const auto &old = previous ? *previous : empty;
  XLOGF(INFO,
        "AccessControlList changed version={} previous_version={} file={} previous_file={} "
        "ro: {} -> {}; rw: {} -> {}; admin: {} -> {}",
        next->version,
        old.version,
        next->file,
        previous ? old.file : "<none>",
        describe(old.ro),
        describe(next->ro),
        describe(old.rw),
        describe(next->rw),
        describe(old.admin),
        describe(next->admin));
  return Void{};
}

Result<std::shared_ptr<const AccessControlList::Snapshot>> AccessControlList::load(const std::string &file,
                                                                                   uint64_t version) const {
  auto snap = std::make_shared<Snapshot>();
  snap->file = file;
  snap->version = version;

  // Strict parsing: any semantic error (key is not an array, non-string entry,
  // unparsable / non-IPv4 CIDR) fails the WHOLE load, same as a TOML syntax error.
  // Lenient skip-and-continue would silently shrink the whitelist on a typo (e.g.
  // rw = ["203.0.113.0/800"] is valid TOML) and could cut off server-internal traffic.
  auto parseSubnets =
      [&file](const toml::table &tbl, std::string_view key, std::vector<folly::CIDRNetworkV4> &out) -> Result<Void> {
    if (!tbl.contains(key)) {
      return Void{};  // missing key = empty list
    }
    const auto *arr = tbl.at(key).as_array();
    if (arr == nullptr) {
      return makeError(StatusCode::kInvalidConfig,
                       fmt::format("AccessControlList: key '{}' in {} is not an array", key, file));
    }
    for (const auto &item : *arr) {
      auto str = item.value<std::string>();
      if (!str.has_value()) {
        return makeError(StatusCode::kInvalidConfig,
                         fmt::format("AccessControlList: key '{}' in {} has a non-string entry", key, file));
      }
      try {
        auto [ip, mask] = folly::IPAddress::createNetwork(*str);
        if (!ip.isV4()) {
          return makeError(StatusCode::kInvalidConfig,
                           fmt::format("AccessControlList: non-IPv4 subnet '{}' in key '{}' of {}", *str, key, file));
        }
        out.emplace_back(ip.asV4(), mask);
      } catch (const std::exception &e) {
        return makeError(
            StatusCode::kInvalidConfig,
            fmt::format("AccessControlList: invalid subnet '{}' in key '{}' of {}: {}", *str, key, file, e.what()));
      }
    }
    return Void{};
  };

  try {
    auto table = toml::parse_file(file);
    // Reject unknown top-level keys: a typo like "admn" would otherwise be silently
    // ignored and publish a snapshot with an EMPTY admin list, instantly cutting off
    // server-internal admin RPC — the exact failure strict parsing is meant to prevent.
    for (const auto &[key, value] : table) {
      auto k = key.str();
      if (k != "ro" && k != "rw" && k != "admin") {
        return makeError(StatusCode::kInvalidConfig,
                         fmt::format("AccessControlList: unknown key '{}' in {} (expected ro / rw / admin)", k, file));
      }
    }
    RETURN_ON_ERROR(parseSubnets(table, "ro", snap->ro));
    RETURN_ON_ERROR(parseSubnets(table, "rw", snap->rw));
    RETURN_ON_ERROR(parseSubnets(table, "admin", snap->admin));
  } catch (const std::exception &e) {
    return makeError(StatusCode::kInvalidConfig, fmt::format("AccessControlList: parse {} failed: {}", file, e.what()));
  }
  return snap;
}

void AccessControlList::reportMetrics(const std::string &instance, bool active) const {
  // Take one snapshot so all three counts describe the same published policy.
  auto snap = active && enabled() ? *snap_.rlock() : nullptr;
  aclRules.set(snap ? snap->ro.size() : 0, monitor::instanceTagSet(instance, "ro"));
  aclRules.set(snap ? snap->rw.size() : 0, monitor::instanceTagSet(instance, "rw"));
  aclRules.set(snap ? snap->admin.size() : 0, monitor::instanceTagSet(instance, "admin"));
}

size_t AccessControlList::roCount() const {
  auto snap = *snap_.rlock();
  return snap ? snap->ro.size() : 0;
}

size_t AccessControlList::rwCount() const {
  auto snap = *snap_.rlock();
  return snap ? snap->rw.size() : 0;
}

size_t AccessControlList::adminCount() const {
  auto snap = *snap_.rlock();
  return snap ? snap->admin.size() : 0;
}

}  // namespace hf3fs::net
