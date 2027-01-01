#include "common/net/ib/IBConnect.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <fmt/core.h>
#include <fmt/format.h>
#include <folly/IPAddressV4.h>
#include <folly/IPAddressV6.h>
#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/Range.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <infiniband/verbs.h>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/net/Client.h"
#include "common/net/ib/IBConnectService.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"
#include "common/serde/ClientContext.h"
#include "common/utils/Address.h"
#include "common/utils/Duration.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "common/utils/RobinHood.h"
#include "common/utils/SysResource.h"
#include "common/utils/UtcTime.h"

#ifdef NDEBUG
#define INJECT_DELAY()
#define INJECT_CONNECTION_LOST()
#else
#define INJECT_DELAY()                                               \
  do {                                                               \
    if (IBConnectService::delayMs() != 0) {                          \
      auto delay = folly::Random::rand32(delayMs());                 \
      co_await folly::coro::sleep(std::chrono::milliseconds(delay)); \
    }                                                                \
  } while (0)
#define INJECT_CONNECTION_LOST()                           \
  do {                                                     \
    if (IBConnectService::connectionLost()) {              \
      XLOGF(WARN, "Inject connection lost");               \
      co_return hf3fs::makeError(RPCCode::kConnectFailed); \
    }                                                      \
  } while (0)
#endif

#define CHECK_CONFIG_POSITIVE(v)                                                 \
  do {                                                                           \
    if ((v) <= 0) {                                                              \
      XLOGF(ERR, "IBSocket {} invalid config, " #v " {} <= 0", describe(), (v)); \
    }                                                                            \
  } while (0)

#define CHECK_CONFIG_LE(v1, v2)                                                                   \
  do {                                                                                            \
    if ((v1) > (v2)) {                                                                            \
      XLOGF(ERR, "IBSocket {} invalid config, " #v1 " {} > " #v2 " {}.", describe(), (v1), (v2)); \
      return -1;                                                                                  \
    }                                                                                             \
  } while (0)

namespace hf3fs::net {

namespace {
monitor::CountRecorder connecting("common.ib.connecting", {}, false);
monitor::CountRecorder accepting("common.ib.accepting", {}, false);
monitor::CountRecorder connectFailed("common.ib.connect_failed");
monitor::CountRecorder acceptedFailed("common.ib.accept_failed");
monitor::CountRecorder acceptRejectedByConnLimit("common.ib.accept_rejected_conn_limit");
monitor::CountRecorder acceptRejectedByConcurrency("common.ib.accept_rejected_concurrency");

monitor::LatencyRecorder connectLatency("common.ib.connect_latency");
monitor::LatencyRecorder acceptLatency("common.ib.accept_latency");

// Per-stage latency for connect
monitor::LatencyRecorder connectQueryLatency("common.ib.connect_query_latency");
monitor::LatencyRecorder connectSetupLatency("common.ib.connect_setup_latency");
monitor::LatencyRecorder connectRpcLatency("common.ib.connect_rpc_latency");
monitor::LatencyRecorder connectReadyLatency("common.ib.connect_ready_latency");

struct ConnectAttemptStats {
  ConnectAttemptStats() { connecting.addSample(1); }

  ~ConnectAttemptStats() {
    connecting.addSample(-1);
    connectLatency.addSample(SteadyClock::now() - begin);
    if (stage) {
      connectFailed.addSample(1, {{monitor::TagKey::kTag, stage}});
    }
  }

  SteadyTime begin = SteadyClock::now();
  const char *stage = "init";
};
}  // namespace

/* IBConnectService */
CoTryTask<IBQueryRsp> IBConnectService::query(serde::CallContext &ctx, const IBQueryReq &req) {
  INJECT_DELAY();
  XLOGF_IF(FATAL, !IBManager::initialized(), "IBDevice not initialized.");

  XLOGF(DBG, "IBConnectService::query get request from {}", ctx.peer());
  if (!ctx.transport()->isTCP()) {
    XLOGF(ERR, "IBConnectService::query from a non TCP transport!");
    co_return makeError(StatusCode::kInvalidArg);
  }

  IBQueryRsp rsp;
  for (const auto &dev : IBDevice::all()) {
    IBDeviceInfo devInfo;
    devInfo.dev = dev->id();
    devInfo.dev_name = dev->name();
    for (const auto &[portNum, port] : dev->ports()) {
      if (auto state = port.attr.rlock()->state; state != IBV_PORT_ACTIVE && state != IBV_PORT_ACTIVE_DEFER) {
        XLOGF(WARN, "Skip IBDevice {} port {}, state {}", dev->name(), portNum, static_cast<int>(state));
        continue;
      }
      auto &portInfo = devInfo.ports.emplace_back();
      portInfo.port = portNum;
      portInfo.link_layer = port.attr.rlock()->link_layer;
      for (const auto &zone : port.zones) {
        portInfo.zones.push_back(zone);
      }
    }
    if (devInfo.ports.empty()) {
      XLOGF(WARN, "Skip IBDevice {}, no active ports", devInfo.dev_name);
      continue;
    }
    rsp.devices.push_back(devInfo);
  }

  XLOGF(DBG, "IBConnectService::query return {}", rsp);

  co_return rsp;
}

CoTryTask<IBConnectRsp> IBConnectService::connect(serde::CallContext &ctx, const IBConnectReq &req) {
  INJECT_DELAY();

  auto maxQueueTime = config_.ibconnect_max_queue_time();
  auto received =
      ctx.packet().timestamp ? UtcTime::fromMicroseconds(ctx.packet().timestamp->serverReceived) : UtcClock::now();
  if (maxQueueTime.count() > 0) {
    auto queued = UtcClock::now() - received;
    if (queued > maxQueueTime) {
      auto msg = fmt::format("IBConnect request rejected, queued {} > {}", queued, maxQueueTime);
      XLOGF(WARN, "{}", msg);
      co_return makeError(RPCCode::kRequestRefused, std::move(msg));
    }
  }

  XLOGF_IF(FATAL, !IBManager::initialized(), "IBDevice not initialized.");

  XLOGF(DBG,
        "IBConnectService::connect get request from {}, target device {}:{}",
        ctx.peer(),
        req.target_devname,
        req.target_port);
  if (!ctx.transport()->isTCP()) {
    XLOGF(ERR, "IBConnectService::connect from a non TCP transport!");
    co_return makeError(StatusCode::kInvalidConfig);
  }

  auto maxConcurrent = config_.max_concurrent_accepts();
  if (maxConcurrent > 0) {
    bool acquired;
    if (maxQueueTime.count() > 0) {
      auto remaining = maxQueueTime - (UtcClock::now() - received);
      if (remaining.count() <= 0) {
        acceptRejectedByConcurrency.addSample(1);
        co_return makeError(RPCCode::kConnectFailed, "too many concurrent accepts");
      }
      acquired = co_await acceptSem_.co_try_wait_for(remaining);
    } else {
      co_await acceptSem_.co_wait();
      acquired = true;
    }
    if (!acquired) {
      XLOGF(WARN, "IBConnectService::connect rejected: accept concurrency limit reached (max {})", maxConcurrent);
      acceptRejectedByConcurrency.addSample(1);
      co_return makeError(RPCCode::kConnectFailed, "too many concurrent accepts");
    }
  }
  auto acceptSemGuard = folly::makeGuard([this, maxConcurrent]() {
    if (maxConcurrent > 0) {
      acceptSem_.signal();
    }
  });

  // Atomically reserve a connection slot before the accept work. A load/check
  // followed by a later increment allows concurrent requests to exceed maxConn.
  auto maxConn = config_.max_accepted_connections();
  auto previousCount = connectionCount_->fetch_add(1, std::memory_order_acq_rel);
  if (maxConn > 0 && previousCount >= static_cast<int64_t>(maxConn)) {
    connectionCount_->fetch_sub(1, std::memory_order_acq_rel);
    XLOGF(WARN, "IBConnectService::connect rejected: connection count {} >= max {}", previousCount, maxConn);
    acceptRejectedByConnLimit.addSample(1);
    co_return makeError(RPCCode::kConnectFailed, "too many connections");
  }
  auto connectionReservation = folly::makeGuard([this] { connectionCount_->fetch_sub(1, std::memory_order_acq_rel); });

  auto dev = IBDevice::get(req.target_dev);
  if (!dev || dev->name() != req.target_devname) {
    XLOGF(ERR, "IBConnectService can't find device {} {}:{}", req.target_dev, req.target_devname, req.target_port);
    co_return makeError(RPCCode::kIBDeviceNotFound);
  }
  std::optional<ibv_gid> peerGid;
  if (auto *roceInfo = std::get_if<IBConnectRoCEInfo>(&req.linklayer)) {
    peerGid = roceInfo->gid;
  }
  // Prefer the zone the client negotiated & reported; openPort falls back to
  // inferring the zone from the peer GID when this one is unusable/empty.
  auto port = dev->openPort(req.target_port, req.zone, peerGid);
  if (port.hasError()) {
    XLOGF(CRITICAL,
          "IBConnectService::connect failed to open {}:{}, result {}",
          dev->name(),
          req.target_port,
          port.error());
    co_return makeError(RPCCode::kIBOpenPortFailed);
  }

  auto ibsocket = std::make_unique<IBSocket>(config_, std::move(*port), connectionCount_);
  // IBSocket owns the reservation now and releases it in its destructor.
  connectionReservation.dismiss();
  if (auto result = ibsocket->accept(ctx.transport()->peerIP(), req, acceptTimeout_()); result.hasError()) {
    XLOGF(ERR,
          "IBConnectService::connect failed to accept from {}, error {}",
          ctx.transport()->peerIP().str(),
          result.error());
    co_return makeError(result.error());
  }
  auto info = ibsocket->getConnectInfo();
  CO_RETURN_ON_ERROR(info);

  accept_(std::move(ibsocket));

  co_return IBConnectInfo(*info);
}

/* IBSocket */
struct MatchedDevice {
  uint8_t remote;
  uint8_t remotePort;
  uint8_t local;
  uint8_t localPort;
  std::string zone;

  std::string describe() const {
    if (zone.empty()) {
      return fmt::format("{{local {}:{} remote {}:{}}}", local, localPort, remote, remotePort);
    } else {
      return fmt::format("{{local {}:{}, remote {}:{}, zone {}}}", local, localPort, remote, remotePort, zone);
    }
  }
};

static bool checkDeviceMatch(const IBDeviceInfo::PortInfo &remotePort,
                             const IBDevice &local,
                             const IBDevice::Port &localPort,
                             int8_t localPortNum,
                             std::set<std::string> &zones) {
  std::set_intersection(remotePort.zones.begin(),
                        remotePort.zones.end(),
                        localPort.zones.begin(),
                        localPort.zones.end(),
                        std::inserter(zones, zones.begin()));

  auto attr = localPort.attr.rlock();
  if (attr->state != IBV_PORT_ACTIVE && attr->state != IBV_PORT_ACTIVE_DEFER) {
    XLOGF(WARN, "Skip inactive port {}:{}", local.name(), localPortNum);
    return false;
  }
  if (attr->link_layer != remotePort.link_layer) {
    XLOGF(WARN,
          "Skip port {}:{}, linklayer {} != {}",
          local.name(),
          localPortNum,
          fmt::ibvLinklayerName(remotePort.link_layer),
          fmt::ibvLinklayerName(attr->link_layer));
    return false;
  }
  return true;
}

void IBQueryRsp::findMatchDevices(const std::string &describe,
                                  std::vector<IBQueryRsp::Match> &ibMatches,
                                  std::vector<IBQueryRsp::Match> &roceMatches,
                                  bool checkZone,
                                  RDMAAffinity affinity) {
  for (const auto &remote : devices) {
    for (const auto &remotePort : remote.ports) {
      if (remotePort.link_layer != IBV_LINK_LAYER_INFINIBAND && remotePort.link_layer != IBV_LINK_LAYER_ETHERNET) {
        XLOGF(WARN, "Skip remote port {}:{} with invalid linklayer", remote.dev_name, remotePort.port);
        continue;
      }
      for (const auto &local : IBDevice::all()) {
        if (!affinity.allows(local->id())) continue;
        for (const auto &[localPortNum, localPort] : local->ports()) {
          std::set<std::string> zones;
          if (!checkDeviceMatch(remotePort, *local, localPort, localPortNum, zones)) {
            continue;
          }
          if (checkZone && zones.empty()) {
            continue;
          }
          IBQueryRsp::Match match;
          match.remoteDev = remote.dev;
          match.remoteDevName = remote.dev_name;
          match.remotePort = remotePort.port;
          match.localDev = local;
          match.localPort = localPortNum;
          match.zone = zones.empty() ? "" : *zones.begin();
          if (localPort.attr.rlock()->link_layer == IBV_LINK_LAYER_INFINIBAND) {
            ibMatches.push_back(match);
          } else {
            roceMatches.push_back(match);
          }
          XLOGF(DBG, "IBSocket {} find match devices {}", describe, match.describe());
        }
      }
    }
  }
}

Result<IBQueryRsp::Match> IBQueryRsp::selectDevice(const std::string &describe,
                                                   uint64_t base,
                                                   uint32_t slot,
                                                   const std::function<bool(uint64_t nicId)> &suppressed) {
  auto matches = selectDevices(describe, base, slot, 1, suppressed);
  RETURN_ON_ERROR(matches);
  return std::move(matches->front());
}

Result<std::vector<IBQueryRsp::Match>> IBQueryRsp::selectDevices(const std::string &describe,
                                                                 uint64_t base,
                                                                 uint32_t slot,
                                                                 size_t maxMatches,
                                                                 const std::function<bool(uint64_t nicId)> &suppressed,
                                                                 RDMAPathPreference preference,
                                                                 std::span<const RDMAPath> excludedPaths) {
  if (maxMatches == 0) {
    return std::vector<Match>{};
  }
  if (devices.empty()) {
    XLOGF(ERR, "IBSocket {} peer doesn't have active port", describe);
    return makeError(RPCCode::kIBDeviceNotFound, fmt::format("IBSocket {} peer doesn't have active port", describe));
  }

  const auto &[avoidLocalNic, preferredRemoteNic, occupiedRemoteNics, affinity] = preference;
  for (auto checkZone : {true, false}) {
    if (!checkZone) {
      if (!IBManager::instance().config().allow_unknown_zone()) {
        break;
      } else {
        XLOGF(WARN, "IBSocket {} can't select device by zone, fallback to any zone.", describe);
      }
    }

    std::vector<Match> ibMatches;
    std::vector<Match> roceMatches;
    findMatchDevices(describe, ibMatches, roceMatches, checkZone, affinity);

    std::vector<Match> allMatches;
    allMatches.insert(allMatches.end(), ibMatches.begin(), ibMatches.end());
    allMatches.insert(allMatches.end(), roceMatches.begin(), roceMatches.end());
    if (allMatches.empty()) {
      continue;
    }
    auto &matches = (!ibMatches.empty() && IBManager::instance().config().prefer_ibdevice()) ? ibMatches : allMatches;

    // Group by remote NIC and rotate to the slot's target before ordering by health.
    std::vector<uint64_t> nics;
    std::unordered_map<uint64_t, std::vector<const Match *>> byRemoteNic;
    for (const auto &match : matches) {
      auto nic = match.remoteNicId();
      auto &group = byRemoteNic[nic];
      if (group.empty()) {
        nics.push_back(nic);
      }
      group.push_back(&match);
    }
    std::rotate(nics.begin(), nics.begin() + (base + slot) % nics.size(), nics.end());
    auto healthyEnd = nics.end();
    if (suppressed) {
      healthyEnd = std::stable_partition(nics.begin(), nics.end(), [&](uint64_t nic) { return !suppressed(nic); });
    }
    if (preferredRemoteNic) {
      auto preferred = std::find(nics.begin(), nics.end(), *preferredRemoteNic);
      if (preferred != nics.end()) {
        auto first = preferred < healthyEnd ? nics.begin() : healthyEnd;
        std::rotate(first, preferred, preferred + 1);
      }
    }
    auto prioritizeUnusedNics = [&](auto first, auto last) {
      if (occupiedRemoteNics.empty()) {
        return last;
      }
      return std::stable_partition(first, last, [&](uint64_t nic) {
        return std::ranges::find(occupiedRemoteNics, nic) == occupiedRemoteNics.end();
      });
    };
    auto unusedHealthyEnd = prioritizeUnusedNics(nics.begin(), healthyEnd);
    auto unusedSuppressedEnd = prioritizeUnusedNics(healthyEnd, nics.end());

    std::vector<Match> selected;
    auto pick = [&](auto first, auto last, std::optional<uint64_t> avoid) -> const Match * {
      const auto *firstDevice = selected.empty() ? nullptr : selected.front().localDev.get();
      const Match *best = nullptr;
      std::tuple bestRank{true, true, true};
      for (auto it = first; it != last; ++it) {
        const auto &group = byRemoteNic.at(*it);
        auto start = (base + slot + selected.size()) % group.size();
        auto remoteUsed = std::ranges::any_of(selected, [&](const Match &match) { return match.remoteNicId() == *it; });
        for (size_t offset = 0; offset < group.size(); ++offset) {
          auto *match = group[(start + offset) % group.size()];
          auto localNic = match->localNicId();
          if (avoid == localNic || std::ranges::find(excludedPaths, RDMAPath{localNic, *it}) != excludedPaths.end() ||
              std::ranges::any_of(selected, [&](const Match &other) { return other.localNicId() == localNic; })) {
            continue;
          }
          auto sameLocalDevice = match->localDev.get() == firstDevice;
          auto secondary = !affinity.prefers(match->localDev->id());
          if (!secondary && !remoteUsed && !sameLocalDevice) {
            return match;
          }
          // Prefer local PCIe proximity within a health tier, then NIC diversity.
          auto rank = std::tuple{secondary, remoteUsed, sameLocalDevice};
          if (!best || rank < bestRank) {
            best = match;
            bestRank = rank;
          }
        }
      }
      return best;
    };

    auto pickFromRange = [&](auto first, auto last) {
      auto *match = pick(first, last, avoidLocalNic);
      if (!match && selected.empty() && avoidLocalNic) {
        // Reuse a local port when needed to reach a preferred remote NIC.
        match = pick(first, last, std::nullopt);
      }
      return match;
    };
    auto pickInTier = [&](auto first, auto unusedEnd, auto last) {
      if (auto *match = pickFromRange(first, unusedEnd)) {
        return match;
      }
      return pickFromRange(unusedEnd, last);
    };
    while (selected.size() < maxMatches) {
      auto *match = pickInTier(nics.begin(), unusedHealthyEnd, healthyEnd);
      if (!match) {
        match = pickInTier(healthyEnd, unusedSuppressedEnd, nics.end());
      }
      if (!match) {
        break;
      }
      XLOGF(DBG, "IBSocket {} use devices {}", describe, match->describe());
      selected.push_back(*match);
    }
    return selected;
  }

  XLOGF(ERR, "IBSocket {} can't find match device to connect.", describe);
  return makeError(RPCCode::kIBDeviceNotFound, "No match device to connect");
}

Result<IBConnectInfo> IBSocket::getConnectInfo() const {
  static auto hostname = SysResource::hostname().value_or("unknown");
  IBConnectInfo info;
  info.hostname = hostname;
  info.dev = port_.dev()->id();
  info.dev_name = port_.dev()->name();
  info.port = port_.portNum();

  info.mtu = port_.attr().active_mtu;
  info.qp_num = qp_->qp_num;
  if (port_.isInfiniband()) {
    info.linklayer = IBConnectIBInfo{port_.attr().lid};
  } else if (port_.isRoCE()) {
    info.linklayer = IBConnectRoCEInfo{port_.getRoCEv2Gid().first};
  } else {
    XLOGF(ERR, "IBSocket port {} unknown linklayer!", port_);
    return makeError(RPCCode::kIBOpenPortFailed);
  }
  return info;
}

Result<Void> IBSocket::checkPort() const {
  if (!port_) {
    XLOGF(ERR, "IBSocket port {} is not set", port_);
    return makeError(RPCCode::kIBOpenPortFailed);
  }
  if (!port_.isActive()) {
    XLOGF(ERR, "IBSocket port {} is not valiable, state {}", port_, static_cast<int>(port_.attr().state));
    return makeError(RPCCode::kIBOpenPortFailed);
  }
  if (!port_.isInfiniband() && !port_.isRoCE()) {
    XLOGF(ERR, "IBSocket port {} is not IB or RoCE", port_);
    return makeError(RPCCode::kIBOpenPortFailed);
  }
  return Void{};
}

static folly::ConcurrentHashMap<Address, RelativeTime> lastLogErrorTime;

CoTryTask<bool> IBSocket::probeRemoteNic(serde::ClientContext &ctx,
                                         Duration timeout,
                                         IBSocketRuntime &runtime,
                                         uint64_t nic,
                                         AddressList endpoint) {
  net::UserRequestOptions opts;
  opts.timeout = timeout;
  IBQueryReq query;
  auto queryRsp = co_await IBConnect<>::query(ctx, query, &opts);
  if (queryRsp.hasError()) {
    co_return makeError(std::move(queryRsp.error()));
  }

  endpoint = (endpoint.empty() ? ctx.addrs() : endpoint).tcp();
  auto rsp = std::move(*queryRsp);
  bool found = false;
  for (const auto &dev : rsp.devices) {
    for (const auto &port : dev.ports) {
      if (rdmaNicId(dev.dev_name, port.port) == nic) {
        found = true;
        break;
      }
    }
    if (found) {
      break;
    }
  }
  runtime.queryCache.withLock(
      [&](auto &cache) {
        cache.insert_or_assign(endpoint, IBSocketRuntime::CachedQueryRsp{std::move(rsp), SteadyClock::now()});
      },
      endpoint);
  co_return found;
}

uint64_t IBSocketRuntime::deviceSelectorBase(const AddressList &endpoint) {
  auto key = endpoint.tcp();
  return selectorBase.withLock(
      [&](SelectorBaseMap &map) -> uint64_t {
        auto [iter, inserted] = map.try_emplace(key, 0);
        if (inserted) {
          iter->second = folly::Random::rand64();
        }
        return iter->second;
      },
      key);
}

static CoTryTask<IBQueryRsp> queryDevicesImpl(serde::ClientContext &ctx,
                                              Duration timeout,
                                              std::optional<SteadyTime> deadline,
                                              IBSocketRuntime &runtime,
                                              const AddressList &endpoint,
                                              Duration cacheTtl) {
  auto addr = ctx.addr();
  if (!addr.isTCP()) {
    co_return makeError(RPCCode::kInvalidAddr, "RDMA device query requires a TCP address");
  }
  auto begin = SteadyClock::now();
  auto cached = runtime.queryCache.withLock(
      [&](auto &cache) -> std::optional<IBQueryRsp> {
        auto it = cache.find(endpoint);
        if (it != cache.end() && SteadyClock::now() - it->second.cachedAt < cacheTtl) {
          return it->second.rsp;
        }
        return std::nullopt;
      },
      endpoint);
  if (cached) {
    connectQueryLatency.addSample(SteadyClock::now() - begin);
    co_return std::move(*cached);
  }

  if (deadline) {
    timeout = Duration(*deadline - SteadyClock::now());
    if (timeout <= Duration::zero()) {
      co_return makeError(RPCCode::kConnectTimeout, "RDMA negotiation timeout before query");
    }
  }
  UserRequestOptions opts;
  opts.timeout = timeout;
  if (deadline) {
    opts.sendRetryTimes = 0;
  }
  auto result = co_await IBConnect<>::query(ctx, IBQueryReq{}, &opts);
  if (result.hasError()) {
    auto now = RelativeTime::now();
    if (now - lastLogErrorTime[addr] >= 10_s) {
      XLOGF(ERR, "IBSocket failed to query {}, error {}, timeout {}", addr, result.error(), timeout);
      lastLogErrorTime.insert_or_assign(addr, now);
    }
    co_return makeError(std::move(result.error()));
  }
  runtime.queryCache.withLock(
      [&](auto &cache) {
        cache.insert_or_assign(endpoint, IBSocketRuntime::CachedQueryRsp{*result, SteadyClock::now()});
      },
      endpoint);
  connectQueryLatency.addSample(SteadyClock::now() - begin);
  co_return std::move(*result);
}

CoTryTask<IBQueryRsp> IBSocket::queryDevices(serde::ClientContext &ctx,
                                             SteadyTime deadline,
                                             IBSocketRuntime &runtime,
                                             const AddressList &endpoint,
                                             Duration cacheTtl) {
  if (!IBManager::initialized()) {
    XLOGF(CRITICAL, "IBDevice not initialized!");
    co_return makeError(RPCCode::kIBDeviceNotInitialized);
  }
  auto key = (endpoint.empty() ? ctx.addrs() : endpoint).tcp();
  co_return co_await queryDevicesImpl(ctx, Duration::zero(), deadline, runtime, key, cacheTtl);
}

CoTryTask<void> IBSocket::connect(serde::ClientContext &ctx,
                                  Duration timeout,
                                  IBSocketRuntime &runtime,
                                  uint32_t slot,
                                  AddressList endpoint,
                                  bool *rdmaSetupStarted,
                                  Duration minTimeoutForPathFailure,
                                  RDMAConnectHistory *history,
                                  RDMAPathPreference preference,
                                  bool trackConnectRPCTimeouts) {
  if (rdmaSetupStarted) {
    *rdmaSetupStarted = false;
  }
  ConnectAttemptStats stats;
  if (!IBManager::initialized()) {
    XLOGF(CRITICAL, "IBDevice not initialized!");
    co_return makeError(RPCCode::kIBDeviceNotInitialized);
  }

  if (endpoint.empty()) endpoint = ctx.addrs();
  preference.affinity = preference.affinity & endpoint.affinity;
  endpoint = endpoint.tcp();
  // Preserve the per-RPC timeout for legacy single-address connections.
  std::optional<SteadyTime> deadline;
  if (endpoint.size() > 1) {
    deadline = stats.begin + timeout;
  }
  stats.stage = "query";
  auto query = co_await queryDevicesImpl(ctx, timeout, deadline, runtime, endpoint, config_.query_cache_ttl());
  CO_RETURN_ON_ERROR(query);

  if (rdmaSetupStarted) {
    *rdmaSetupStarted = true;
  }
  stats.stage = "select_device";
  auto base = runtime.deviceSelectorBase(endpoint);
  auto pathCooldown = config_.path_failover_cooldown();
  auto permanentlySuppressed = [&](uint64_t nicId) { return runtime.isPathSuppressed(endpoint, nicId, pathCooldown); };
  auto *timedOutNics = history && deadline && trackConnectRPCTimeouts ? &history->timedOutNics : nullptr;
  auto suppressed = [&](uint64_t nicId) {
    return permanentlySuppressed(nicId) ||
           (timedOutNics && std::find(timedOutNics->begin(), timedOutNics->end(), nicId) != timedOutNics->end());
  };
  auto description = fmt::format("RDMA://{}", ctx.addr().toFollyAddress().describe());
  auto select = [&] {
    auto excluded = history ? std::span<const RDMAPath>(history->failedHandshakes) : std::span<const RDMAPath>{};
    return query->selectDevices(description, base, slot, 1, suppressed, preference, excluded);
  };
  auto matches = select();
  if (matches && timedOutNics && !timedOutNics->empty() &&
      (matches->empty() || suppressed(matches->front().remoteNicId()))) {
    // All candidates were suppressed. Start a new temporary selection cycle
    // while retaining the shared path failures.
    timedOutNics->clear();
    matches = select();
  }
  if (history && matches && matches->empty()) {
    history->failedHandshakes.clear();
    matches = select();
  }
  if (matches.hasError()) {
    runtime.queryCache.withLock([&](auto &cache) { cache.erase(endpoint); }, endpoint);
    co_return makeError(std::move(matches.error()));
  }
  const auto &match = matches->front();
  runtime.setSlotNic(endpoint, slot, match.remoteNicId());
  LegacyConnectHealth legacy{runtime, endpoint, minTimeoutForPathFailure, timedOutNics};
  co_return co_await connectSelectedImpl(ctx, match, timeout, deadline, stats.stage, &legacy, nullptr);
}

CoTryTask<void> IBSocket::connectSelected(serde::ClientContext &ctx,
                                          const IBQueryRsp::Match &match,
                                          SteadyTime deadline,
                                          bool *remoteConnectFailed) {
  ConnectAttemptStats stats;
  if (remoteConnectFailed) {
    *remoteConnectFailed = false;
  }
  co_return co_await connectSelectedImpl(ctx,
                                         match,
                                         Duration::zero(),
                                         deadline,
                                         stats.stage,
                                         nullptr,
                                         remoteConnectFailed);
}

CoTryTask<void> IBSocket::connectSelectedImpl(serde::ClientContext &ctx,
                                              const IBQueryRsp::Match &match,
                                              Duration timeout,
                                              std::optional<SteadyTime> deadline,
                                              const char *&stage,
                                              const LegacyConnectHealth *legacy,
                                              bool *remoteConnectFailed) {
  auto addr = ctx.addr();
  if (!addr.isTCP()) {
    co_return makeError(RPCCode::kInvalidAddr, "RDMA negotiation requires a TCP address");
  }
  {
    auto description = describe_.wlock();
    *description = fmt::format("[connect RDMA://{}]", addr.toFollyAddress().describe());
  }
  XLOGF(INFO, "IBSocket {} connect with dev {}", describe(), match.describe());

  stage = "setup";
  auto stageBegin = SteadyClock::now();
  if (deadline && stageBegin >= *deadline) {
    co_return makeError(RPCCode::kConnectTimeout, "RDMA negotiation timeout before setup");
  }
  // The negotiated zone may have no RoCEv2 GID on our side (e.g. it came from a netdev
  // address or an allow_unknown_zone fallback), in which case openPort falls back to
  // another GID. Capture the zone we ACTUALLY opened with: reporting the negotiated one
  // would let the server trust a zone we never used and pick a cross-zone GID.
  std::string localZone;
  auto port = match.localDev->openPort(match.localPort, match.zone, {}, &localZone);
  CO_RETURN_ON_ERROR(port);
  port_ = std::move(*port);
  CO_RETURN_ON_ERROR(checkPort());

  connectConfig_ = config_.clone().toIBConnectConfig(port_.isRoCE());
  if (connectConfig_.start_psn == 0) {
    // pick a random 24-bit PSN per connection so stale packets from a previous
    // QP pair won't be accepted; server adopts it from IBConnectReq::config
    connectConfig_.start_psn = folly::Random::rand32() & 0xffffff;
  }
  if (checkConfig() != 0) {
    co_return makeError(StatusCode::kInvalidConfig, "IBSocket invalid configuration");
  }
  if (qpCreate() != 0) {
    co_return makeError(RPCCode::kConnectFailed, "IBSocket failed to create QP.");
  }
  if (qpInit() != 0) {
    co_return makeError(RPCCode::kConnectFailed, "IBSocket failed to init QP.");
  }
  connectSetupLatency.addSample(SteadyClock::now() - stageBegin);

  // set state to CONNECTING
  auto old = State::INIT;
  if (!state_.compare_exchange_strong(old, State::CONNECTING)) {
    if (old == State::ERROR || closed_) {
      co_return makeError(RPCCode::kSocketClosed, "IBSocket closed before connected");
    }
    XLOGF(FATAL, "IBSocket {} old state {} != INIT", describe(), magic_enum::enum_name(old));
  }

  if (UNLIKELY(closed_)) {
    XLOGF(WARN, "IBSocket {} closed before connected!", describe());
    co_return makeError(RPCCode::kSocketClosed);
  }

  stage = "connect_rpc";
  stageBegin = SteadyClock::now();

  auto info = getConnectInfo();
  CO_RETURN_ON_ERROR(info);

  IBConnectReq connect(*info, match.remoteDev, match.remoteDevName, match.remotePort, connectConfig_);
  // Report the zone our local GID actually belongs to (empty when we fell back to the
  // default GID) so the server picks a same-zone GID instead of inferring it from our
  // GID. Empty -> server falls back to peer-GID inference.
  connect.zone = std::move(localZone);
  UserRequestOptions opts;
  if (deadline) {
    timeout = Duration(*deadline - SteadyClock::now());
    if (timeout <= Duration::zero()) {
      co_return makeError(RPCCode::kConnectTimeout, "RDMA negotiation timeout before connect");
    }
    opts.sendRetryTimes = 0;
  }
  opts.timeout = timeout;

  auto selectedNic = match.remoteNicId();
  // Retain the existing remote health policy for single-path connection calls.
  // Parallel candidates leave attribution to the connection manager.
  auto pathGuard = folly::makeGuard([&] {
    if (legacy && !closed_ && localPortActive()) {
      legacy->runtime.markPathFailure(legacy->endpoint, selectedNic);
    }
  });

  auto connectRsp = co_await IBConnect<>::connect(ctx, connect, &opts);
  if (connectRsp.hasError()) {
    XLOGF(ERR, "IBSocket {} failed to connect, error {}, timeout {}", describe(), connectRsp.error(), timeout);
    auto code = connectRsp.error().code();
    if (remoteConnectFailed) {
      // The caller supplies a bound TCP transport. Local send and waiter failures
      // use kSendFailed or kTimeout. These statuses come from the connect service.
      *remoteConnectFailed = code == RPCCode::kIBDeviceNotFound || code == RPCCode::kIBOpenPortFailed ||
                             code == RPCCode::kRequestRefused || code == RPCCode::kConnectFailed;
    }
    if (legacy) {
      if (code == RPCCode::kConnectTimeout || code == RPCCode::kTimeout) {
        auto *timedOutNics = legacy->timedOutNics;
        if (timedOutNics && std::find(timedOutNics->begin(), timedOutNics->end(), selectedNic) == timedOutNics->end()) {
          timedOutNics->push_back(selectedNic);
        }
        if (timeout < legacy->minTimeoutForPathFailure) {
          pathGuard.dismiss();
        }
      }
      if (code == RPCCode::kIBDeviceNotFound || code == RPCCode::kIBOpenPortFailed) {
        legacy->runtime.queryCache.withLock([&](auto &cache) { cache.erase(legacy->endpoint); }, legacy->endpoint);
      }
    }
    co_return makeError(std::move(connectRsp.error()));
  }
  connectRpcLatency.addSample(SteadyClock::now() - stageBegin);

  INJECT_CONNECTION_LOST();

  stage = "ready";
  stageBegin = SteadyClock::now();
  setPeerInfo(folly::IPAddressV4::fromLong(ctx.addr().ip), *connectRsp);
  if (qpReadyToRecv() != 0) {
    if (closed_) {
      co_return makeError(RPCCode::kSocketClosed, "IBSocket closed before connected");
    }
    co_return makeError(RPCCode::kConnectFailed);
  }
  if (qpReadyToSend() != 0) {
    if (closed_) {
      co_return makeError(RPCCode::kSocketClosed, "IBSocket closed before connected");
    }
    co_return makeError(RPCCode::kConnectFailed);
  }

  // post a empty msg to generate a event and notify remote side,
  // after this msg send success, state will change to State::READY
  auto bufIdx = sendBufs_.front().first;
  sendBufs_.pop();
  if (auto ret = postSend(bufIdx, 0, IBV_SEND_SIGNALED); ret != 0) {
    XLOGF(CRITICAL, "IBSocket {} failed to send empty msg, errno {}", describe(), ret);
    pathGuard.dismiss();  // a local post failure, do not blame the remote NIC
    co_return makeError(RPCCode::kConnectFailed, "IBSocket failed to post first msg");
  }
  XLOGF(INFO, "IBSocket {} connected", describe());

  connectReadyLatency.addSample(SteadyClock::now() - stageBegin);
  stage = nullptr;
  pathGuard.dismiss();

  co_return Void{};
}

Result<Void> IBSocket::accept(folly::IPAddressV4 ip, const IBConnectReq &req, Duration acceptTimeout) {
  auto begin = SteadyClock::now();
  accepting.addSample(1);
  SCOPE_EXIT {
    accepting.addSample(-1);
    acceptLatency.addSample(SteadyClock::now() - begin);
  };
  auto failedGuard = folly::makeGuard([]() { acceptedFailed.addSample(1); });

  RETURN_ON_ERROR(checkPort());

  {
    auto des = describe_.wlock();
    *des = fmt::format("[accept RDMA://{}]", ip.str());
  }
  connectConfig_ = req.config;
  if (checkConfig() != 0) {
    return makeError(StatusCode::kInvalidConfig);
  }

  // create QP, init QP and modify to RTR.
  if (qpCreate() != 0) {
    return makeError(RPCCode::kConnectFailed, "IBSocket failed to create QP");
  }
  if (qpInit() != 0) {
    return makeError(RPCCode::kConnectFailed, "IBSocket failed to init QP.");
  }
  setPeerInfo(ip, req);
  if (qpReadyToRecv() != 0) {
    if (closed_) {
      return makeError(RPCCode::kSocketClosed, "IBSocket closed before connected");
    }
    return makeError(RPCCode::kConnectFailed, "IBSocket failed to modify QP to RTR.");
  }

  // client will send a empty msg to server, then server's QP will turn to READY
  auto state = State::INIT;
  if (!state_.compare_exchange_strong(state, State::ACCEPTED)) {
    if (state == State::ERROR || closed_) {
      return makeError(RPCCode::kSocketClosed, "IBSocket closed before accepted");
    }
    XLOGF(FATAL, "State is not INIT!!!");
  }
  if (UNLIKELY(closed_)) {
    XLOGF(WARN, "IBSocket {} closed before accepted!", describe());
    return makeError(RPCCode::kSocketClosed);
  }
  XLOGF(INFO, "IBSocket {} accepted", describe());

  failedGuard.dismiss();
  acceptTimeout_ = SteadyClock::now() + acceptTimeout;

  return Void{};
}

void IBSocket::setPeerInfo(folly::IPAddressV4 ip, const IBConnectInfo &info) {
  peerIP_ = ip;
  peerInfo_ = info;
  remoteNicId_.store(rdmaNicId(info.dev_name, info.port), std::memory_order_release);

  // use instance to store local dev info, use tag to store remote hostname
  auto local = fmt::format("{}", port_.dev()->name());
  auto peer = info.hostname.empty() ? ip.str() : info.hostname;
  tag_ = monitor::TagSet{{monitor::TagKey::kInstance, local}};
  peerTag_ = monitor::TagSet{{monitor::TagKey::kInstance, local}, {monitor::TagKey::kTag, peer}};

  {
    auto des = describe_.wlock();
    *des = fmt::format("RDMA://{}/{}:{}/{}", peer, info.dev_name, info.port, info.qp_num);
  }
}

std::optional<folly::IPAddressV4> IBSocket::peerIPFromGID() const {
  auto *roceInfo = std::get_if<IBConnectRoCEInfo>(&peerInfo_.linklayer);
  if (roceInfo == nullptr) {
    XLOGF(DBG, "IBSocket {} linklayer is not RoCE, no GID to extract peer IP", describe());
    return std::nullopt;
  }
  const ibv_gid &gid = roceInfo->gid;
  // In the 16 bytes of a RoCE v2 GID, the IPv4 address is encoded as IPv4-mapped IPv6
  // (::ffff:a.b.c.d), with the last 4 bytes being the peer IP.
  auto ipv6 = folly::IPAddressV6::fromBinary(folly::ByteRange(gid.raw, sizeof(gid.raw)));
  if (!ipv6.isIPv4Mapped()) {
    XLOGF(DBG, "IBSocket {} RoCE GID {} is not IPv4-mapped, can't extract peer IP", describe(), gid);
    return std::nullopt;
  }
  auto peerIP = ipv6.createIPv4();
  XLOGF(DBG, "IBSocket {} extract peer IP {} from RoCE GID {}", describe(), peerIP, gid);
  return peerIP;
}

int IBSocket::checkConfig() const {
  XLOGF_IF(FATAL, device() == nullptr, "device() == nullptr");

  CHECK_CONFIG_POSITIVE(connectConfig_.max_sge);
  CHECK_CONFIG_POSITIVE(connectConfig_.max_rdma_wr);
  CHECK_CONFIG_POSITIVE(connectConfig_.max_rdma_wr_per_post);
  CHECK_CONFIG_POSITIVE(connectConfig_.max_rd_atomic);
  CHECK_CONFIG_POSITIVE(connectConfig_.buf_size);
  CHECK_CONFIG_POSITIVE(connectConfig_.send_buf_cnt);
  CHECK_CONFIG_POSITIVE(connectConfig_.buf_ack_batch);
  CHECK_CONFIG_POSITIVE(connectConfig_.buf_signal_batch);
  CHECK_CONFIG_POSITIVE(connectConfig_.event_ack_batch);
  CHECK_CONFIG_POSITIVE(connectConfig_.buf_ack_batch);

  CHECK_CONFIG_LE(connectConfig_.max_sge, (uint32_t)device()->attr().max_sge);
  CHECK_CONFIG_LE(connectConfig_.max_rdma_wr_per_post, connectConfig_.max_rdma_wr);
  CHECK_CONFIG_LE(connectConfig_.max_rd_atomic, (uint32_t)device()->attr().max_qp_rd_atom);
  CHECK_CONFIG_LE(connectConfig_.qpMaxSendWR(), (uint32_t)device()->attr().max_qp_wr);
  CHECK_CONFIG_LE(connectConfig_.qpMaxCQEntries(), (uint32_t)device()->attr().max_cqe);
  CHECK_CONFIG_LE(connectConfig_.buf_ack_batch, connectConfig_.send_buf_cnt);
  CHECK_CONFIG_LE(connectConfig_.buf_signal_batch, connectConfig_.send_buf_cnt);

  return 0;
}

int IBSocket::qpCreate() {
  XLOGF(DBG, "IBSocket {} create QP.", describe());
  if (!port_.isActive()) {
    XLOGF(ERR, "IBSocket {} dev {}:{} not active", describe(), device()->name(), port_.portNum());
    return -1;
  }

  channel_.reset(ibv_create_comp_channel(device()->context()));
  if (UNLIKELY(!channel_)) {
    XLOGF(ERR, "IBSocket {} failed to create complection channel, errno {}", describe(), errno);
    return -1;
  }
  int flags = fcntl(channel_->fd, F_GETFL);
  if (UNLIKELY(flags == -1)) {
    XLOGF(ERR, "IBSocket {} failed to get fd flags of complection channel, errno {}", describe(), errno);
    return -1;
  }
  if (UNLIKELY(fcntl(channel_->fd, F_SETFL, flags | O_NONBLOCK))) {
    XLOGF(ERR, "IBSocket {} failed to set O_NONBLOCK on fd of complection channel, errno {}", describe(), errno);
    return -1;
  }

  const auto compVector = device()->selectCQVector(config_.cq_vector_strategy());
  if (!compVector) {
    XLOGF(ERR, "IBSocket {} failed to select a valid CQ completion vector", describe());
    return -1;
  }
  XLOGF(DBG,
        "IBSocket {} create CQ with vector {} of {}",
        describe(),
        *compVector,
        device()->context()->num_comp_vectors);
  cq_.reset(ibv_create_cq(device()->context(), connectConfig_.qpMaxCQEntries(), nullptr, channel_.get(), *compVector));
  if (UNLIKELY(!cq_)) {
    XLOGF(ERR, "IBSocket {} failed to create CQ, errno {}", describe(), errno);
    return -1;
  }

  int ret = ibv_req_notify_cq(cq_.get(), 0);
  if (UNLIKELY(ret)) {
    XLOGF(ERR, "IBSocket {} failed to request notify CQ, errno {}", describe(), ret);
    return -1;
  }

  ibv_qp_init_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_context = nullptr;
  attr.send_cq = cq_.get();
  attr.recv_cq = cq_.get();
  attr.srq = nullptr;
  attr.cap.max_send_wr = connectConfig_.qpMaxSendWR();
  attr.cap.max_recv_wr = connectConfig_.qpMaxRecvWR();
  attr.cap.max_send_sge = connectConfig_.max_sge;
  attr.cap.max_recv_sge = 1;
  attr.cap.max_inline_data = 0;
  attr.qp_type = IBV_QPT_RC;
  attr.sq_sig_all = 0;

  qp_.reset(ibv_create_qp(device()->pd(), &attr));
  if (UNLIKELY(!qp_)) {
    XLOGF(ERR, "IBSocket {} failed to create QP, errno {}", describe(), errno);
    return -1;
  }

  // Register in the device's per-port socket registry so a local port-down event can
  // force this QP to ERROR immediately (see IBDevice::closeSocketsOnPort).
  portRegistration_ = device()->registerSocket(qp_.get(), port_.portNum());

  return initBufs();
}

int IBSocket::qpInit() {
  XLOGF(DBG, "IBSocket {} init QP.", describe());

  ibv_qp_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_state = IBV_QPS_INIT;
  attr.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
  attr.pkey_index = connectConfig_.pkey_index;
  attr.port_num = port_.portNum();

  int ret = ibv_modify_qp(qp_.get(), &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
  if (ret != 0) {
    XLOGF(ERR, "IBSocket {} failed to init QP, errno {}", describe(), errno);
    return -1;
  }

  return 0;
}

int IBSocket::qpReadyToRecv() {
  XLOGF(DBG, "IBSocket {} modify QP to RTR.", describe());

  ibv_qp_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_state = IBV_QPS_RTR;
  attr.path_mtu = std::min(port_.attr().active_mtu, (enum ibv_mtu)peerInfo_.mtu);
  attr.dest_qp_num = peerInfo_.qp_num;
  attr.rq_psn = connectConfig_.start_psn;
  attr.max_dest_rd_atomic = connectConfig_.max_rd_atomic;
  attr.min_rnr_timer = connectConfig_.min_rnr_timer;

  if (port_.attr().link_layer != peerInfo_.getLinkerLayerType()) {
    XLOGF(ERR,
          "IBSocket local linklayer {} != remote linklayer {}",
          fmt::ibvLinklayerName(port_.attr().link_layer),
          fmt::ibvLinklayerName(static_cast<int>(peerInfo_.getLinkerLayerType())));
    return -1;
  }
  if (port_.attr().link_layer == IBV_LINK_LAYER_INFINIBAND) {
    auto conn = std::get<IBConnectIBInfo>(peerInfo_.linklayer);
    attr.ah_attr.is_global = 0;
    attr.ah_attr.dlid = conn.lid;
  } else if (port_.attr().link_layer == IBV_LINK_LAYER_ETHERNET) {
    auto conn = std::get<IBConnectRoCEInfo>(peerInfo_.linklayer);
    XLOGF(DBG,
          "IBSocket {} modify QP to RTR, linklayer ETHERNET, dgid {}, tc {}",
          describe(),
          conn.gid,
          connectConfig_.traffic_class);
    attr.ah_attr.is_global = 1;
    attr.ah_attr.grh.dgid = conn.gid;
    attr.ah_attr.grh.flow_label = 0;
    attr.ah_attr.grh.sgid_index = port_.getRoCEv2Gid().second;
    attr.ah_attr.grh.hop_limit = 255;
    attr.ah_attr.grh.traffic_class = connectConfig_.traffic_class;
  } else {
    assert(false);
    XLOGF(ERR, "IBSocket unknown linklayer {}", port_.attr().link_layer);
    return -1;
  }

  attr.ah_attr.sl = connectConfig_.sl;
  attr.ah_attr.src_path_bits = 0;
  attr.ah_attr.port_num = port_.portNum();
  int mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC |
             IBV_QP_MIN_RNR_TIMER;
  int ret = ibv_modify_qp(qp_.get(), &attr, mask);
  if (ret != 0) {
    if (closed_) {
      XLOGF(WARN, "IBSocket {} closed before connected, can't modify QP to RTR, errno {}", describe(), ret);
    } else {
      XLOGF(ERR,
            "IBSocket {} failed to modify QP to RTR, errno {}, peer {}, config {}",
            describe(),
            ret,
            peerInfo_,
            connectConfig_);
    }
    return -1;
  }

  // post receive buffer
  for (size_t idx = 0; idx < recvBufs_.getBufCnt(); idx++) {
    if (UNLIKELY(postRecv(idx))) {
      return -1;
    }
  }

  return 0;
}

int IBSocket::qpReadyToSend() {
  XLOGF(DBG, "IBSocket {} modify QP to RTS.", describe());

  ibv_qp_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_state = IBV_QPS_RTS;
  attr.timeout = connectConfig_.timeout;
  attr.retry_cnt = connectConfig_.retry_cnt;
  attr.rnr_retry = connectConfig_.rnr_retry;
  attr.sq_psn = connectConfig_.start_psn;
  attr.max_rd_atomic = connectConfig_.max_rd_atomic;
  int ret = ibv_modify_qp(
      qp_.get(),
      &attr,
      IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
  if (ret != 0) {
    if (closed_) {
      XLOGF(WARN, "IBSocket {} closed before connected, can't modify QP to RTS, errno {}", describe(), errno);
    } else {
      XLOGF(ERR, "IBSocket {} failed to modify QP to RTS, errno {}", describe(), errno);
    }
    return -1;
  }
  // Publish only after the transition succeeded: from here on send WRs may be posted.
  qpSendReady_.store(true, std::memory_order_release);
  sendBufs_.push(sendBufs_.getBufCnt());
  rdmaSem_.signal(connectConfig_.max_rdma_wr);
  ackBufAvailable_.store(connectConfig_.qpAckBufs());

  return 0;
}

int IBSocket::initBufs() {
  XLOGF(DBG, "IBSocket {} init socket buffers.", describe());

  size_t bufSize = connectConfig_.buf_size;
  size_t numSend = connectConfig_.send_buf_cnt;
  size_t numRecv = connectConfig_.qpMaxRecvWR();
  auto bufMem =
      BufferMem::create(device(), bufSize, numSend + numRecv, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_RELAXED_ORDERING);
  if (bufMem.hasError()) {
    return -1;
  }
  mem_.emplace(std::move(*bufMem));

  sendBufs_.init(mem_->ptr, mem_->mr, bufSize, numSend);
  recvBufs_.init(mem_->ptr + bufSize * numSend, mem_->mr, bufSize, numRecv);

  return 0;
}

}  // namespace hf3fs::net
