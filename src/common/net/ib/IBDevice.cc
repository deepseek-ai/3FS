#include "IBDevice.h"

#include <algorithm>
#include <arpa/inet.h>
#include <asm-generic/errno.h>
#include <bits/types/struct_itimerspec.h>
#include <bits/types/struct_timespec.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fmt/core.h>
#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/IPAddress.h>
#include <folly/IPAddressV4.h>
#include <folly/IPAddressV6.h>
#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/Range.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/Subprocess.h>
#include <folly/Synchronized.h>
#include <folly/experimental/TimerFD.h>
#include <folly/functional/Partial.h>
#include <folly/logging/xlog.h>
#include <folly/small_vector.h>
#include <folly/system/Shell.h>
#include <folly/system/ThreadName.h>
#include <ifaddrs.h>
#include <infiniband/verbs.h>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

#include "GidQuery.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/net/EventLoop.h"
#include "common/net/IfAddrs.h"
#include "common/net/ib/IBSocket.h"
#include "common/utils/Duration.h"
#include "common/utils/FdWrapper.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "common/utils/String.h"

using namespace folly::literals::shell_literals;

namespace hf3fs::net {

namespace {
monitor::ValueRecorder deviceCnt("common.ib.devicecnt", {});
monitor::CountRecorder mrcnt("common.ib.mrcnt", {}, false);
monitor::CountRecorder mrSize("common.ib.mrsize", {}, false);
monitor::CountRecorder mrError("common.ib.mrerr");
monitor::LatencyRecorder mrLatency("common.ib.mr_reg_latency");
monitor::CountRecorder events("common.ib.events");
monitor::CountRecorder asyncEventReadFailed("common.ib.async_event_read_failed");

monitor::TagSet getPortTags(const IBDevice &device, uint8_t portNum, const std::set<std::string> &ports) {
  monitor::TagSet tag;
  tag.addTag(monitor::TagKey::kInstance, fmt::format("{}:{}", device.name(), portNum));
  tag.addTag(monitor::TagKey::kTag, fmt::format("{}", fmt::join(ports.begin(), ports.end(), ";")));
  return tag;
}

// Number of physical lanes encoded by ibv_port_attr::active_width.
// The encoding is a bitmask defined by the IB spec: 1x=1, 4x=2, 8x=4, 12x=8, 2x=16.
uint32_t ibWidthToLanes(uint8_t activeWidth) {
  switch (activeWidth) {
    case 1:
      return 1;  // 1x
    case 2:
      return 4;  // 4x
    case 4:
      return 8;  // 8x
    case 8:
      return 12;  // 12x
    case 16:
      return 2;  // 2x
    default:
      return 0;
  }
}

// Per-lane signaling rate (Gbit/sec) encoded by ibv_port_attr::active_speed.
// Values rounded to the nearest Gbps; FDR10/FDR fractional rates are close enough for
// budgeting purposes.
uint32_t ibSpeedToGbpsPerLane(uint8_t activeSpeed) {
  switch (activeSpeed) {
    case 1:
      return 2;  // SDR  2.5
    case 2:
      return 5;  // DDR  5
    case 4:
      return 10;  // QDR  10
    case 8:
      return 10;  // FDR10 10.3125
    case 16:
      return 14;  // FDR  14.0625
    case 32:
      return 25;  // EDR  25
    case 64:
      return 50;  // HDR  50
    case 128:
      return 100;  // NDR  100
    case 256:
      return 200;  // XDR  200
    default:
      return 0;
  }
}

struct RoCEv2GIDResult {
  std::pair<ibv_gid, uint8_t> defaultGid;
  std::map<std::string, std::pair<ibv_gid, uint8_t>> zoneGids;
};

Result<RoCEv2GIDResult> queryAllRoCEv2GIDs(const IBDevice &device,
                                           uint8_t portNum,
                                           int gidTableLength,
                                           const std::vector<IBConfig::Subnet> &subnets) {
  const auto &devname = device.name();
  std::vector<std::pair<ibv_gid, uint8_t>> allGids;
#if !HF3FS_HAVE_IBV_QUERY_GID_EX
  auto driverId = device.gidDriverId();
#endif
  // Keep the existing connection-path scan budget; diagnostics dump the full table.
  for (int index = 0; index < std::min(gidTableLength, 32); index++) {
    ibv_gid gid{};
    uint32_t gidType = 0;
#if HF3FS_HAVE_IBV_QUERY_GID_EX
    ibv_gid_entry entry{};
    auto ret = ibv_query_gid_ex(device.context(), portNum, index, &entry, 0);
    gid = entry.gid;
    gidType = entry.gid_type;
#else
    auto ret = ibv_query_gid(device.context(), portNum, index, &gid);
#endif
    if (ret != 0) {
      auto error = ret > 0 ? ret : errno;
      if (error == ENODATA) {
        continue;
      }
      return makeError(RPCCode::kIBOpenPortFailed,
                       fmt::format("{}:{} GID[{}] query failed, errno {}", devname, portNum, index, error));
    }
    auto ip = folly::IPAddressV6::fromBinary(folly::ByteRange(gid.raw, sizeof(gid.raw)));
    if (ip.isZero()) {
      continue;
    }
    if (ip.isLinkLocal()) {
      XLOGF(DBG, "{}:{} skip GID {}, ip {}", devname, portNum, index, ip.str());
      continue;
    }
#if !HF3FS_HAVE_IBV_QUERY_GID_EX
    auto type = queryGidType(device.context(), portNum, index, driverId);
    if (type.hasError()) {
      return makeError(std::move(type.error()));
    }
    gidType = *type;
#endif
    if (gidType != kGidTypeRoCEv2) {
      XLOGF(DBG, "{}:{} skip GID {}, type {} is not RoCE v2", devname, portNum, index, gidType);
      continue;
    }

    XLOGF(DBG, "{}:{} found RoCE v2 GID, index {}, ip {}", devname, portNum, index, ip.str());
    allGids.emplace_back(gid, index);
  }

  if (allGids.empty()) {
    XLOGF(ERR, "{}:{} RoCE v2 GID not found", devname, portNum);
    return makeError(RPCCode::kIBOpenPortFailed, "RoCE v2 GID not found");
  }

  RoCEv2GIDResult result;

  // Build zoneGids: for each GID, match its IPv4 against subnets to determine zones.
  for (const auto &[gid, index] : allGids) {
    auto ip = folly::IPAddressV6::fromBinary(folly::ByteRange(gid.raw, sizeof(gid.raw)));
    if (ip.isIPv4Mapped()) {
      auto ipv4 = ip.createIPv4();
      for (const auto &subnet : subnets) {
        if (ipv4.inSubnet(subnet.subnet().ip(), subnet.subnet().mask())) {
          for (const auto &zone : subnet.network_zones()) {
            if (!result.zoneGids.contains(zone)) {
              result.zoneGids[zone] = {gid, index};
            }
          }
        }
      }
    }
  }

  std::vector<std::string> zoneEntries;
  zoneEntries.reserve(result.zoneGids.size());
  for (const auto &[z, p] : result.zoneGids) {
    zoneEntries.push_back(fmt::format("{}:{}", z, p.second));
  }

  // defaultGid: prefer first GID matching a subnet, else first valid GID.
  result.defaultGid = allGids.front();
  for (const auto &[gid, index] : allGids) {
    auto ip = folly::IPAddressV6::fromBinary(folly::ByteRange(gid.raw, sizeof(gid.raw)));
    if (ip.isIPv4Mapped()) {
      auto ipv4 = ip.createIPv4();
      for (const auto &subnet : subnets) {
        if (ipv4.inSubnet(subnet.subnet().ip(), subnet.subnet().mask())) {
          result.defaultGid = {gid, index};
          XLOGF(INFO,
                "{}:{} queryAllRoCEv2GIDs: {} GIDs, default index {}, zones [{}]",
                devname,
                portNum,
                allGids.size(),
                index,
                fmt::join(zoneEntries, ", "));
          return result;
        }
      }
    }
  }

  XLOGF(INFO,
        "{}:{} queryAllRoCEv2GIDs: {} GIDs, no subnet match, default index {}, zones [{}]",
        devname,
        portNum,
        allGids.size(),
        result.defaultGid.second,
        fmt::join(zoneEntries, ", "));
  return result;
}

}  // namespace

using IBDevPort = std::pair<std::string, uint8_t>;
using NetDev = std::string;

static Result<std::map<IBDevPort, NetDev>> ibdev2netdev() {
  auto command = "env -i bash -l -c /usr/sbin/ibdev2netdev"_shellify();
  auto subprocess = folly::Subprocess(command, folly::Subprocess::Options().pipeStdout());
  String output;
  while (true) {
    char buf[4096];
    ssize_t rsize = ::read(subprocess.stdoutFd(), buf, sizeof(buf));
    if (rsize == 0) {
      break;
    } else if (rsize < 0) {
      XLOGF(ERR, "Failed to run ibdev2netdev, read from stdout failed, errno {}", errno);
      // folly::Subprocess aborts if destroyed without being waited on
      subprocess.kill();
      subprocess.wait();
      return makeError(RPCCode::kIBInitFailed, "Failed to run ibdev2netdev");
    }
    output.append(&buf[0], &buf[rsize]);
  }
  output = folly::trimWhitespace(output);

  auto ret = subprocess.wait();
  if (ret.exitStatus() != 0) {
    XLOGF(ERR, "Failed to run ibdev2netdev, ret code {}", ret.exitStatus());
    return makeError(RPCCode::kIBInitFailed, "Failed to run ibdev2netdev");
  }

  XLOGF(INFO, "ibdev2netdev: {}", output);
  std::map<IBDevPort, NetDev> map;
  std::vector<String> lines;
  folly::split('\n', output, lines, true);
  for (const auto &line : lines) {
    std::vector<String> fields;
    folly::split(" ", line, fields, true);
    auto devName = fields[0];
    auto port = folly::tryTo<uint8_t>(fields[2]);
    auto netDev = fields[4];
    // todo: test with multiple port devices!
    if (port.hasError()) {
      XLOGF(ERR, "Failed to parse port {} from ibdev2netdev output!", fields[2]);
    } else if (*port != 1) {
      XLOGF(WARN, "IBDevice is not tested with multiple port devices!!!");
    }
    map[{devName, *port}] = netDev;
    XLOGF(INFO, "ibdev2netdev parsed: {} => {}", devName, netDev);
  }

  return map;
}

static bool comparePortAttr(ibv_port_attr a, ibv_port_attr b) {
  return a.link_layer == b.link_layer && a.state == b.state && a.lid == b.lid && a.active_mtu == b.active_mtu;
}

Result<IBConfig::Network> IBConfig::Network::from(std::string_view str) {
  try {
    auto [ip, mask] = folly::IPAddress::createNetwork(str);
    if (ip.isV4()) {
      return IBConfig::Network{folly::CIDRNetworkV4(ip.asV4(), mask)};
    }
    XLOGF(ERR, "Subnet {} is not IPV4", str);
  } catch (std::runtime_error &ex) {
    XLOGF(ERR, "Failed to parse subnet {}, exception: {}", str, ex.what());
  }
  return makeError(StatusCode::kInvalidArg);
}

/* IBDevice */
const std::vector<IBDevice::Ptr> &IBDevice::all() { return IBManager::instance().allDevices(); }

Result<std::vector<IBDevice::Ptr>> IBDevice::openAll(const IBConfig &config) {
  auto ib2net = ibdev2netdev();
  if (ib2net.hasError()) {
    XLOGF(WARN, "Failed to load ibdev2netdev, maybe running in container.");
    ib2net = std::map<IBDevPort, NetDev>();
  }

  auto ifaddrs = IfAddrs::load();
  if (ifaddrs.hasError()) {
    XLOGF(ERR, "Failed to load ifaddrs, error {}", ifaddrs.error());
    return makeError(RPCCode::kIBInitFailed);
  }

  int deviceCnt = 0;
  auto deviceList = ibv_get_device_list(&deviceCnt);
  if (deviceList == nullptr) {
    XLOGF(ERR, "Failed to load verbs device list, errno {}", errno);
    return makeError(RPCCode::kIBInitFailed, "Failed to load verbs devices.");
  }
  SCOPE_EXIT { ibv_free_device_list(deviceList); };
  if (deviceCnt <= 0) {
    XLOGF(WARN, "No RDMA devices!!!");
    return makeError(RPCCode::kIBInitFailed, "No usable RDMA devices.");
  }

  std::vector<IBDevice::Ptr> devices;
  for (int idx = 0; idx < deviceCnt; idx++) {
    auto dev = deviceList[idx];
    auto devId = devices.size();
    auto devName = ibv_get_device_name(dev);

    auto device = IBDevice::open(dev, devId, *ib2net, *ifaddrs, config);
    if (device.hasError()) {
      if (config.skip_unusable_device()) {
        XLOGF(CRITICAL, "Failed to open IBDevice {}, error {}, skip it", devName, device.error());
        continue;
      }
      XLOGF(ERR, "IBDevice failed to open device {}, error {}", devName, device.error());
      return makeError(device.error());
    }
    if (device.value()->ports().empty()) {
      XLOGF(INFO, "IBDevice skip {} because it doesn't have available ports.", devName);
      continue;
    }
    XLOGF(INFO, "IBDevice add {}, id {}, {} available ports", devName, devId, device.value()->ports().size());
    devices.emplace_back(std::move(*device));
  }

  if (devices.size() > kMaxDeviceCnt) {
    XLOGF(CRITICAL,
          "too many ibdevices {} > kMaxDeviceCnt {}, please specify device_filter",
          devices.size(),
          kMaxDeviceCnt);
    return makeError(StatusCode::kInvalidArg);
  }

  return devices;
}

std::set<std::string> IBDevice::getDefaultZone(const IBConfig &config, const std::string &devName, uint8_t portNum) {
  auto fallback =
      config.default_network_zone().empty() ? std::string(IBConfig::kUnknownZone) : config.default_network_zone();
  if (fallback.starts_with("$")) {
    auto envName = fallback.substr(1);
    auto env = std::getenv(envName.c_str());
    if (!env || strlen(env) == 0) {
      XLOGF(CRITICAL,
            "IBDevice default network zone ENV {} not set, {}:{} fallback to {}!",
            envName,
            devName,
            portNum,
            IBConfig::kUnknownZone);
      return {std::string(IBConfig::kUnknownZone)};
    } else {
      XLOGF(INFO, "IBDevice {}:{} set to default zone {}, specified by ENV {}", devName, portNum, env, envName);
      return {std::string(env)};
    }
  }
  XLOGF(CRITICAL, "IBDevice {}:{} can't set zone by IP, fallback to {}", devName, portNum, fallback);
  return {fallback};
}

Result<IBDevice::Ptr> IBDevice::open(ibv_device *dev,
                                     uint8_t devId,
                                     std::map<std::pair<std::string, uint8_t>, std::string> ib2net,
                                     std::multimap<std::string, IfAddrs::Addr> ifaddrs,
                                     const IBConfig &config) {
  IBDevice::Ptr device(new IBDevice());
  device->devId_ = devId;
  device->name_ = ibv_get_device_name(dev);
  device->context_.reset(ibv_open_device(dev));
  if (!device->context_) {
    XLOGF(ERR, "IBDevice failed to open {}, errno {}", device->name_, errno);
    return makeError(RPCCode::kIBInitFailed);
  }
  const auto numVectors = device->context()->num_comp_vectors;
  if (numVectors <= 0) {
    XLOGF(ERR, "IBDevice {} has no completion vectors: {}", device->name_, numVectors);
    return makeError(RPCCode::kIBInitFailed);
  }
#if !HF3FS_HAVE_IBV_QUERY_GID_EX
  device->gidDriverId_ = queryGidDriverId(device->name());
  XLOGF_IF(WARN, !device->gidDriverId_, "{} cannot resolve GID ioctl driver ID; trying sysfs", device->name());
#endif
  device->pd_.reset(ibv_alloc_pd(device->context_.get()));
  if (!device->pd_) {
    XLOGF(ERR, "IBDevice failed to alloc pd for {}, errno {}", device->name_, errno);
    return makeError(RPCCode::kIBInitFailed);
  }
  if (auto ret = ibv_query_device(device->context_.get(), &device->attr_); ret != 0) {
    XLOGF(ERR, "IBDevice failed to query device {}, errno {}", device->name_, errno);
    return makeError(RPCCode::kIBInitFailed);
  }

  auto filter = [&filter = config.device_filter()](std::string name) {
    return filter.empty() || std::find(filter.begin(), filter.end(), name) != filter.end();
  };

  std::set<uint8_t> ports;
  for (uint8_t portNum = 1; portNum <= device->attr_.phys_port_cnt; portNum++) {
    auto iter = ib2net.find({device->name_, portNum});
    auto netdev = (iter != ib2net.end()) ? std::optional(iter->second) : std::nullopt;
    if (filter(device->name_) || (netdev && filter(*netdev))) {
      ports.emplace(portNum);
    } else {
      XLOGF(INFO, "Skip device {}, port {} because it's not in device filter.", device->name_, portNum);
    }
  }

  auto flags = fcntl(device->context()->async_fd, F_GETFL);
  if (flags < 0) {
    XLOGF(ERR, "IBDevice {} failed to get async fd flags, errno {}", device->name(), errno);
    return makeError(RPCCode::kIBInitFailed);
  }
  auto ret = fcntl(device->context()->async_fd, F_SETFL, flags | O_NONBLOCK);
  if (ret < 0) {
    XLOGF(ERR, "IBDevice {} failed to set async fd to NONBLOCK, errno {}", device->name(), errno);
    return makeError(RPCCode::kIBInitFailed);
  }

  for (uint8_t portNum = 1; portNum <= device->attr_.phys_port_cnt; portNum++) {
    if (!ports.contains(portNum)) {
      continue;
    }

    ibv_port_attr portAttr;
    if (auto ret = ibv_query_port(device->context_.get(), portNum, &portAttr); ret != 0) {
      XLOGF(ERR, "IBDevice failed to query port {} of device {}, errno {}", portNum, device->name_, ret);
      return makeError(RPCCode::kIBInitFailed);
    }
    if (portAttr.link_layer != IBV_LINK_LAYER_ETHERNET && portAttr.link_layer != IBV_LINK_LAYER_INFINIBAND) {
      XLOGF(WARN,
            "IBDevice skip port {} of device {}, linklayer {} is not RoCE or INFINIBAND.",
            portNum,
            device->name_,
            portAttr.link_layer);
      continue;
    }
    bool inactive = (portAttr.state != IBV_PORT_ACTIVE && portAttr.state != IBV_PORT_ACTIVE_DEFER);
    XLOGF_IF(WARN,
             inactive,
             "IBDevice {} port {} is not active, state {}, skip {}",
             device->name_,
             portNum,
             magic_enum::enum_name(portAttr.state),
             config.skip_inactive_ports());
    if (inactive && config.skip_inactive_ports()) {
      continue;
    }

    Port port;
    port.addrs = getIBPortAddrs(ib2net, ifaddrs, device->name_, portNum);
    if (portAttr.link_layer == IBV_LINK_LAYER_ETHERNET) {
      if (!port.addrs.empty()) {
        port.zones = getZonesByAddrs(port.addrs, config, device->name_, portNum);
      }
      auto gidResult = queryAllRoCEv2GIDs(*device, portNum, portAttr.gid_tbl_len, config.subnets());
      RETURN_ON_ERROR(gidResult);
      for (const auto &[zone, gidPair] : gidResult->zoneGids) {
        port.zones.insert(zone);
      }
    } else {
      port.zones = getZonesByAddrs(port.addrs, config, device->name_, portNum);
    }
    if (port.zones.empty()) {
      port.zones = getDefaultZone(config, device->name_, portNum);
    }
    port.attr = portAttr;
    if (!config.allow_unknown_zone() && port.zones == std::set<std::string>{std::string(IBConfig::kUnknownZone)}) {
      XLOGF(CRITICAL, "IBDevice {}:{}'s zone is unknown!!!", device->name_, portNum);
      return makeError(StatusCode::kInvalidConfig);
    }
    XLOGF(INFO,
          "IBDevice {} add active port {}, linklayer {}, addrs {}, zones {}",
          device->name_,
          portNum,
          fmt::ibvLinklayerName(portAttr.link_layer),
          fmt::join(port.addrs.begin(), port.addrs.end(), ";"),
          fmt::join(port.zones.begin(), port.zones.end(), ";"));
    device->ports_[portNum] = std::move(port);
  }

  device->cqVectorStrategy_ = config.cq_vector_strategy();
  auto cqVectors = CQVectorSelector::candidates(numVectors, config.cq_vector_skip_zero(), config.cq_vectors());
  // Only validate cq_vectors on devices with usable ports: openAll drops the others, and
  // a device excluded by device_filter must not fail to open over vectors it never uses.
  if (cqVectors.empty() && !device->ports_.empty()) {
    XLOGF(ERR,
          "IBDevice {} has {} completion vectors, cq_vectors {} names a vector it does not have",
          device->name_,
          numVectors,
          fmt::join(config.cq_vectors(), ","));
    return makeError(RPCCode::kIBInitFailed);
  }
  device->cqVectorSelector_ =
      std::make_unique<CQVectorSelector>(numVectors, std::move(cqVectors), folly::Random::rand32());
  XLOGF(INFO,
        "IBDevice {} CQ vector strategy {}, completion vectors {}, candidate vectors [{}], process-random vector {}",
        device->name_,
        magic_enum::enum_name(device->cqVectorStrategy_),
        numVectors,
        fmt::join(device->cqVectorSelector_->candidateVectors(), ","),
        device->cqVectorSelector_->processRandomVector());

  return device;
}

std::vector<folly::IPAddressV4> IBDevice::getIBPortAddrs(const IB2NetMap &ibdev2netdev,
                                                         const IfAddrs::Map &ifaddrs,
                                                         const std::string &devName,
                                                         uint8_t portNum) {
  auto key = IBDevPort{devName, portNum};
  if (!ibdev2netdev.contains(key)) {
    XLOGF(WARN, "IBDevice {}:{}'s netdev is unknown, maybe running in container.", devName, portNum);
    return {};
  }
  auto netdev = ibdev2netdev.at(key);
  auto [begin, end] = ifaddrs.equal_range(netdev);
  if (begin == end) {
    XLOGF(WARN, "IfAddr of {}:{} -> {} not found, maybe running in container!", devName, portNum, netdev);
    return {};
  }
  XLOGF_IF(WARN, begin == end, "IfAddr of {} not found!!", netdev);
  std::vector<folly::IPAddressV4> addrs;
  addrs.reserve(std::distance(begin, end));
  while (begin != end) {
    addrs.push_back(begin->second.ip);
    begin++;
  }
  XLOGF(INFO, "IBDevice {}:{} IP addrs {}", devName, portNum, fmt::join(addrs.begin(), addrs.end(), ","));
  return addrs;
}

std::set<std::string> IBDevice::getZonesByAddrs(std::vector<folly::IPAddressV4> addrs,
                                                const IBConfig &config,
                                                const std::string &devName,
                                                uint8_t portNum) {
  std::set<std::string> zones;
  for (const auto addr : addrs) {
    for (const auto &subnet : config.subnets()) {
      if (addr.inSubnet(subnet.subnet().ip(), subnet.subnet().mask())) {
        XLOGF(INFO,
              "IBDevice {}:{} addr {} in subnet {}, add network zones {}",
              devName,
              portNum,
              addr,
              subnet.subnet(),
              fmt::join(subnet.network_zones().begin(), subnet.network_zones().end(), ","));
        for (const auto &zone : subnet.network_zones()) {
          zones.insert(zone);
        }
      }
    }
  }
  return zones;
}

Result<IBPort> IBDevice::openPort(size_t portNum,
                                  const std::string &zone,
                                  std::optional<ibv_gid> peerGid,
                                  std::string *chosenZone) const {
  if (deviceFailed_) {
    return makeError(RPCCode::kIBDeviceNotFound, fmt::format("device {} has failed", name_));
  }
  if (!ports_.contains(portNum)) {
    XLOGF(ERR, "IBDevice {} doesn't have port {}", name_, portNum);
    return makeError(RPCCode::kIBDeviceNotFound, fmt::format("port {}:{} not found", name_, portNum));
  }
  ibv_port_attr attr;
  if (auto ret = ibv_query_port(context(), portNum, &attr); ret != 0) {
    XLOGF(CRITICAL, "IBDevice failed to query port {} of device {}, errno {}", portNum, name_, ret);
    return makeError(RPCCode::kIBOpenPortFailed, fmt::format("query port {}:{} failed, err {}", name_, portNum, ret));
  }
  if (!comparePortAttr(attr, *ports_.at(portNum).attr.rlock())) {
    RETURN_ON_ERROR(updatePort(portNum));
  }

  std::optional<std::pair<ibv_gid, uint8_t>> rocev2Gid;
  // Zone whose GID was actually chosen; empty when the default GID is used (or on a
  // non-RoCE port). Reported back through `chosenZone` so callers can tell which zone
  // their connection really landed on.
  std::string selectedZone;
  if (attr.link_layer == IBV_LINK_LAYER_ETHERNET) {
    auto gidResult = queryAllRoCEv2GIDs(*this, portNum, attr.gid_tbl_len, IBManager::instance().config().subnets());
    RETURN_ON_ERROR(gidResult);

    // Determine the local RoCEv2 GID for this port. Priority:
    //   1. explicit `zone` (the zone the peer negotiated and reported via connect),
    //   2. zone inferred from the peer GID IP,
    //   3. the port's default GID.
    auto lookupZoneGid = [&](const std::string &z) -> std::optional<std::pair<ibv_gid, uint8_t>> {
      // Never match an empty zone: an empty network_zone in the config (illegal but not
      // currently rejected) would otherwise surface as an empty key in zoneGids and make
      // an empty-zone request spuriously hit a GID.
      if (z.empty()) {
        return std::nullopt;
      }
      auto it = gidResult->zoneGids.find(z);
      if (it == gidResult->zoneGids.end()) {
        return std::nullopt;
      }
      return it->second;
    };

    // 1. explicit zone from the caller (server path: zone reported by the client).
    if (auto gid = lookupZoneGid(zone)) {
      rocev2Gid = gid;
      selectedZone = zone;
    }
    // 2. infer the peer's zone from its GID IP, then answer with a same-zone GID.
    if (!rocev2Gid && peerGid) {
      auto ip = folly::IPAddressV6::fromBinary(folly::ByteRange(peerGid->raw, sizeof(peerGid->raw)));
      if (ip.isIPv4Mapped()) {
        auto ipv4 = ip.createIPv4();
        for (const auto &subnet : IBManager::instance().config().subnets()) {
          if (!ipv4.inSubnet(subnet.subnet().ip(), subnet.subnet().mask())) {
            continue;
          }
          for (const auto &z : subnet.network_zones()) {
            if (auto gid = lookupZoneGid(z)) {
              rocev2Gid = gid;
              selectedZone = z;
              break;
            }
          }
          if (rocev2Gid) {
            break;
          }
        }
      }
    }

    if (rocev2Gid) {
      XLOGF_IF(INFO,
               gidResult->zoneGids.size() > 1,
               "IBDevice {}:{} openPort using GID index {} for zone {}",
               name_,
               portNum,
               rocev2Gid->second,
               selectedZone);
      // The caller asked for a specific zone but this port could only satisfy it via
      // peer-GID inference. Warn so a cross-zone GID selection / subnet-config drift is
      // visible instead of silently landing on a different zone.
      if (!zone.empty() && zone != selectedZone) {
        XLOGF(WARN,
              "IBDevice {}:{} openPort zone '{}' unavailable on this port, using GID index {} for zone '{}'",
              name_,
              portNum,
              zone,
              rocev2Gid->second,
              selectedZone);
      }
    } else {
      // 3. fall back to the port's default GID.
      rocev2Gid = gidResult->defaultGid;
      XLOGF_IF(WARN,
               !zone.empty(),
               "IBDevice {}:{} openPort zone '{}' not usable, using default GID index {}",
               name_,
               portNum,
               zone,
               rocev2Gid->second);
    }
  }

  if (deviceFailed_) {
    return makeError(RPCCode::kIBDeviceNotFound, fmt::format("device {} has failed", name_));
  }
  if (chosenZone) {
    *chosenZone = std::move(selectedZone);
  }
  return IBPort(shared_from_this(), portNum, attr, rocev2Gid);
}

namespace {
uint64_t activeLinkSpeedGbps(const ibv_port_attr &attr) {
  if (attr.state != IBV_PORT_ACTIVE && attr.state != IBV_PORT_ACTIVE_DEFER) {
    return 0;
  }
  return uint64_t{ibWidthToLanes(attr.active_width)} * ibSpeedToGbpsPerLane(attr.active_speed);
}
}  // namespace

uint64_t IBDevice::linkSpeedGbps(uint8_t portNum) const {
  auto it = ports_.find(portNum);
  return it == ports_.end() ? 0 : activeLinkSpeedGbps(*it->second.attr.rlock());
}

uint64_t IBDevice::linkSpeedGbps() const {
  uint64_t best = 0;
  for (const auto &[portNum, port] : ports_) {
    best = std::max(best, activeLinkSpeedGbps(*port.attr.rlock()));
  }
  return best;
}

Result<Void> IBDevice::updatePort(size_t portNum) const {
  if (!ports_.contains(portNum)) {
    XLOGF(ERR, "IBDevice {} doesn't have port {}", name_, portNum);
    return makeError(RPCCode::kIBOpenPortFailed, fmt::format("port {}:{} not found", name_, portNum));
  }

  const auto &port = ports_.at(portNum);
  auto wlock = port.attr.wlock();
  if (deviceFailed_) {
    return makeError(RPCCode::kIBDeviceNotFound, fmt::format("device {} has failed", name_));
  }
  ibv_port_attr attr;
  if (auto ret = ibv_query_port(context(), portNum, &attr); ret != 0) {
    XLOGF(CRITICAL, "IBDevice failed to query port {} of device {}, errno {}", portNum, name_, ret);
    return makeError(RPCCode::kIBOpenPortFailed, fmt::format("query port {}:{} failed, err {}", name_, portNum, ret));
  }

  if (!comparePortAttr(attr, *wlock)) {
    if (attr.state != IBV_PORT_ACTIVE && attr.state != IBV_PORT_ACTIVE_DEFER) {
      XLOGF(WARN, "IBDevice {}:{} port attr update, old {} => new {}", name_, portNum, *wlock, attr);
    } else {
      XLOGF(INFO, "IBDevice {}:{} port attr update, old {} => new {}", name_, portNum, *wlock, attr);
    }
  } else {
    XLOGF(DBG, "IBDevice {}:{} port attr update, old {} => new {}", name_, portNum, *wlock, attr);
  }

  auto becameInactive = (wlock->state == IBV_PORT_ACTIVE || wlock->state == IBV_PORT_ACTIVE_DEFER) &&
                        attr.state != IBV_PORT_ACTIVE && attr.state != IBV_PORT_ACTIVE_DEFER;
  *wlock = attr;
  if (attr.state == IBV_PORT_ACTIVE || attr.state == IBV_PORT_ACTIVE_DEFER) {
    deviceCnt.set(1, getPortTags(*this, portNum, port.zones));
  } else {
    deviceCnt.set(-1, getPortTags(*this, portNum, port.zones));
  }
  wlock.unlock();

  // The registry takes its lock before the port lock during registration.
  // Close only after releasing the port lock, including when the periodic query detects a missed event.
  if (becameInactive && IBManager::instance().config().close_connections_on_port_down()) {
    auto closed = closeSocketsOnPort(portNum);
    XLOGF_IF(WARN, closed != 0, "IBDevice {} force {} sockets on port {} to error", name(), closed, portNum);
  }

  return Void{};
}

ibv_mr *IBDevice::regMemory(void *addr, size_t length, int access, int dmaBuf) const {
  auto begin = SteadyClock::now();
  ibv_mr *mr = nullptr;
  if (dmaBuf < 0) {
    mr = ibv_reg_mr(pd_.get(), addr, length, access);
  } else {
#if HF3FS_ENABLE_GDR
    mr = ibv_reg_dmabuf_mr(pd_.get(), 0, length, reinterpret_cast<uintptr_t>(addr), dmaBuf, access);
#else
    errno = EOPNOTSUPP;
#endif
  }
  if (UNLIKELY(!mr)) {
    XLOGF(CRITICAL,
          "IBDevice {} failed to reg_mr, addr {}, length {}, access {}, errno {}",
          name(),
          addr,
          length,
          access,
          errno);
    mrError.addSample(1,
                      {{monitor::TagKey::kInstance, name()}, {monitor::TagKey::kTag, folly::to<std::string>(errno)}});
    return nullptr;
  }

  XLOGF(DBG, "IBDevice {} reg_mr, addr {}, length {}, access {}, mr {}", name(), addr, length, access, (void *)mr);
  auto tag = monitor::TagSet{{monitor::TagKey::kInstance, name()}};
  mrcnt.addSample(1, tag);
  mrSize.addSample(length, tag);
  mrLatency.addSample(SteadyClock::now() - begin, tag);
  return mr;
}

int IBDevice::deregMemory(ibv_mr *mr) const {
  auto length = mr ? mr->length : 0;
  auto ret = ibv_dereg_mr(mr);
  if (UNLIKELY(ret)) {
    XLOGF(CRITICAL, "IBDevice {} failed to dereg_mr {}, ret {}", name(), (void *)mr, ret);
    mrError.addSample(1, {{monitor::TagKey::kInstance, name()}, {monitor::TagKey::kTag, folly::to<std::string>(ret)}});
    return ret;
  }

  XLOGF(DBG, "IBDevice {} dereg_mr mr {}", name(), (void *)mr);
  auto tag = monitor::TagSet{{monitor::TagKey::kInstance, name()}};
  mrcnt.addSample(-1, tag);
  mrSize.addSample(-length, tag);
  return ret;
}

class IBDevice::BackgroundRunner : public EventLoop::EventHandler,
                                   public std::enable_shared_from_this<BackgroundRunner> {
 public:
  static std::shared_ptr<BackgroundRunner> create() {
    auto fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (fd < 0) {
      XLOGF(ERR, "Failed to create timer fd, errno {}", errno);
      return {};
    }

#ifdef NDEBUG
#define IB_RUNNER_INTERVAL 15
#else
#define IB_RUNNER_INTERVAL 5
#endif
    static_assert(IB_RUNNER_INTERVAL > 0);

    itimerspec spec{{IB_RUNNER_INTERVAL, 0}, {IB_RUNNER_INTERVAL, 0}};
    auto ret = timerfd_settime(fd, 0, &spec, nullptr);
    XLOGF_IF(FATAL, ret != 0, "timerfd_settime failed, errno {}", errno);
    return std::make_shared<BackgroundRunner>(fd);
  }

  BackgroundRunner(int fd)
      : timer_(fd) {}

  int fd() const override { return timer_; }
  void handleEvents(uint32_t /* events */) override {
    std::array<char, 64> buf;
    while (true) {
      auto read = ::read(timer_, buf.data(), buf.size());
      if (read < (int)buf.size()) {
        break;
      }
    }

    for (auto &dev : IBDevice::all()) {
      dev->checkAsyncEvent();
      for (auto &[portNum, port] : dev->ports()) {
        dev->updatePort(portNum);
      }
    }
  }

 private:
  FdWrapper timer_;
};

class IBDevice::AsyncEventHandler : public EventLoop::EventHandler {
 public:
  AsyncEventHandler(IBDevice::Ptr dev)
      : dev_(dev) {}

  int fd() const override { return dev_->context()->async_fd; }
  void handleEvents(uint32_t /* epollEvents */) override { return dev_->checkAsyncEvent(); }

 private:
  IBDevice::Ptr dev_;
};

std::atomic<uint64_t> IBDevice::fatalEvent{0};

bool IBDevice::PortSocketRegistration::forceQpError() const {
  auto qp = qp_.lock();
  if (*qp == nullptr) {
    return false;
  }
  ibv_qp_attr attr{.qp_state = IBV_QPS_ERR};
  auto ret = ibv_modify_qp(*qp, &attr, IBV_QP_STATE);
  XLOGF_IF(CRITICAL, ret != 0, "failed to force QP to ERR, ret {}", ret);
  return true;
}

void IBDevice::PortSocketRegistration::clear() { *qp_.lock() = nullptr; }

IBDevice::PortSocketRegistrationPtr IBDevice::registerSocket(ibv_qp *qp, uint8_t portNum) const {
  auto registration = PortSocketRegistrationPtr(new PortSocketRegistration(qp));
  auto guard = portSockets_.lock();
  guard->operator[](portNum).insert(registration);

  // Serialize this check with closeSocketsOnPort. If a port-down event updated the
  // live port state before this QP reached the registry, the event sweep may already
  // have completed; force the newly registered QP to ERROR here so it cannot miss the
  // event and wait for the normal QP timeout.
  auto port = ports_.find(portNum);
  if (IBManager::instance().config().close_connections_on_port_down() && port != ports_.end()) {
    auto state = port->second.attr.rlock()->state;
    if (deviceFailed_ || (state != IBV_PORT_ACTIVE && state != IBV_PORT_ACTIVE_DEFER)) {
      registration->forceQpError();
    }
  }
  return registration;
}

void IBDevice::unregisterSocket(const PortSocketRegistrationPtr &registration, uint8_t portNum) const {
  auto guard = portSockets_.lock();
  auto it = guard->find(portNum);
  if (it != guard->end()) {
    it->second.erase(registration);
    if (it->second.empty()) {
      guard->erase(it);
    }
  }
}

size_t IBDevice::closeSocketsOnPort(uint8_t portNum) const {
  PortSocketSet registrations;
  {
    auto guard = portSockets_.lock();
    auto it = guard->find(portNum);
    if (it == guard->end()) {
      return 0;
    }
    registrations = it->second;
  }

  size_t closed = 0;
  for (const auto &registration : registrations) {
    closed += registration->forceQpError();
  }
  return closed;
}

void IBDevice::checkAsyncEvent(int (*getEvent)(ibv_context *, ibv_async_event *)) const {
  XLOGF(DBG, "IBDevice {} check async event.", name());

  // The async fd is registered with EPOLLET and is non-blocking: drain *all* pending
  // events until EAGAIN, otherwise events beyond the first would be lost until the
  // next edge (e.g. simultaneous port-down events on multiple ports).
  while (true) {
    ibv_async_event event;
    auto ret = getEvent(context(), &event);
    if (ret != 0) {
      auto error = errno;
      if (error == EINTR) {
        continue;
      }
      if (error != EAGAIN && error != EWOULDBLOCK) {
        asyncEventReadFailed.addSample(
            1,
            {{monitor::TagKey::kInstance, name()}, {monitor::TagKey::kTag, fmt::format("{}", error)}});
        XLOGF(CRITICAL, "IBDevice {} failed to get async event, fd {}, errno {}", name(), context()->async_fd, error);
      }
      return;
    }
    // Event objects must stay alive through ack; do not destroy their verbs resources in handleAsyncEvent.
    SCOPE_EXIT { ibv_ack_async_event(&event); };
    handleAsyncEvent(event);
  }
}

void IBDevice::markPortDown(uint8_t portNum) const {
  auto port = ports_.find(portNum);
  if (port == ports_.end()) {
    return;
  }
  port->second.attr.wlock()->state = IBV_PORT_DOWN;
  deviceCnt.set(-1, getPortTags(*this, portNum, port->second.zones));
}

void IBDevice::handleAsyncEvent(const ibv_async_event &event, void (*dumpDevices)(std::string_view) noexcept) const {
  auto eventName = std::string(magic_enum::enum_name(event.event_type));
  if (eventName.empty()) {
    eventName = fmt::format("UNKNOWN_{}", static_cast<int>(event.event_type));
  }
  auto recordEvent = [&](std::optional<int> portNum = {}) {
    events.addSample(1,
                     {{monitor::TagKey::kInstance, eventName},
                      {monitor::TagKey::kTag, portNum ? fmt::format("{}:{}", name(), *portNum) : name()}});
  };
  switch (event.event_type) {
    case IBV_EVENT_CQ_ERR:
      recordEvent();
      // CQ failure can lose completions; the normal QP flush path cannot safely recover its in-flight RDMA.
      XLOGF(DFATAL, "IBDevice {} get event {}, cq {}", name(), eventName, fmt::ptr(event.element.cq));
      break;
    case IBV_EVENT_QP_FATAL:
    case IBV_EVENT_QP_REQ_ERR:
    case IBV_EVENT_QP_ACCESS_ERR:
    case IBV_EVENT_PATH_MIG_ERR:
      recordEvent();
      XLOGF(ERR,
            "IBDevice {} get event {}, qp {} (qpn {})",
            name(),
            eventName,
            fmt::ptr(event.element.qp),
            event.element.qp->qp_num);
      break;
    case IBV_EVENT_SRQ_ERR:
      recordEvent();
      XLOGF(ERR, "IBDevice {} get event {}, srq {}", name(), eventName, fmt::ptr(event.element.srq));
      break;
    case IBV_EVENT_WQ_FATAL:
      recordEvent();
      XLOGF(ERR, "IBDevice {} get event {}, wq {}", name(), eventName, fmt::ptr(event.element.wq));
      break;
    case IBV_EVENT_COMM_EST:
    case IBV_EVENT_SQ_DRAINED:
    case IBV_EVENT_PATH_MIG:
    case IBV_EVENT_QP_LAST_WQE_REACHED:
      recordEvent();
      XLOGF(DBG,
            "IBDevice {} get event {}, qp {} (qpn {})",
            name(),
            eventName,
            fmt::ptr(event.element.qp),
            event.element.qp->qp_num);
      break;
    case IBV_EVENT_SRQ_LIMIT_REACHED:
      recordEvent();
      XLOGF(DBG, "IBDevice {} get event {}, srq {}", name(), eventName, fmt::ptr(event.element.srq));
      break;
    case IBV_EVENT_DEVICE_FATAL:
      recordEvent();
      XLOGF(CRITICAL, "IBDevice {} get event {}", name(), eventName);
      deviceFailed_ = true;
      for (auto &[portNum, _] : ports_) {
        markPortDown(portNum);
      }
      if (IBManager::instance().config().close_connections_on_port_down()) {
        for (auto &[portNum, _] : ports_) {
          auto closed = closeSocketsOnPort(portNum);
          XLOGF_IF(CRITICAL, closed != 0, "IBDevice {} force {} sockets on port {} to error", name(), closed, portNum);
        }
      }
      ++IBDevice::fatalEvent;
      break;
    case IBV_EVENT_PORT_ERR:
      recordEvent(event.element.port_num);
      XLOGF(CRITICAL, "IBDevice {}:{} get event {}", name(), event.element.port_num, eventName);
      markPortDown(event.element.port_num);
      updatePort(event.element.port_num);
      if (IBManager::instance().config().close_connections_on_port_down()) {
        auto closed = closeSocketsOnPort(event.element.port_num);
        XLOGF_IF(CRITICAL,
                 closed != 0,
                 "IBDevice {} force {} sockets on port {} to error",
                 name(),
                 closed,
                 event.element.port_num);
      }
      break;
    case IBV_EVENT_PORT_ACTIVE:
    case IBV_EVENT_LID_CHANGE:
    case IBV_EVENT_PKEY_CHANGE:
    case IBV_EVENT_SM_CHANGE:
    case IBV_EVENT_CLIENT_REREGISTER:
    case IBV_EVENT_GID_CHANGE:
      recordEvent(event.element.port_num);
      XLOGF(INFO, "IBDevice {}:{} get event {}", name(), event.element.port_num, eventName);
      updatePort(event.element.port_num);
      break;
    default:
      recordEvent();
      XLOGF(WARN, "IBDevice {} get unexpected async event {}", name(), eventName);
      break;
  }
  if (event.event_type == IBV_EVENT_PORT_ERR || event.event_type == IBV_EVENT_PORT_ACTIVE ||
      event.event_type == IBV_EVENT_GID_CHANGE) {
    (dumpDevices ? dumpDevices : &IBDevice::dumpAllDevices)(eventName);
  }
}

void IBDevice::dumpGidTable(ibv_context *context,
                            std::string_view name,
                            [[maybe_unused]] std::optional<uint32_t> driverId,
                            uint8_t port,
                            const ibv_port_attr &attr,
                            std::string_view reason) noexcept {
  try {
    XLOGF(INFO, "IBDevice {}:{} GID table begin, reason {}, entries {}", name, port, reason, attr.gid_tbl_len);
    for (int index = 0; index < attr.gid_tbl_len; ++index) {
      ibv_gid gid{};
      uint32_t gidType = 0;
#if HF3FS_HAVE_IBV_QUERY_GID_EX
      ibv_gid_entry entry{};
      auto ret = ibv_query_gid_ex(context, port, index, &entry, 0);
      gid = entry.gid;
      gidType = entry.gid_type;
#else
      auto ret = ibv_query_gid(context, port, index, &gid);
#endif
      auto error = ret > 0 ? ret : (ret ? errno : 0);
      if (error && error != ENODATA) {
        XLOGF(INFO, "IBDevice {}:{} GID[{}] unavailable, errno {}", name, port, index, error);
        continue;
      }
      bool empty = error == ENODATA || (gid.global.subnet_prefix == 0 && gid.global.interface_id == 0);
      if (empty) {
        gid = {};
        gidType = 0;
      }
#if !HF3FS_HAVE_IBV_QUERY_GID_EX
      if (!empty && attr.link_layer == IBV_LINK_LAYER_ETHERNET) {
        auto type = queryGidType(context, port, index, driverId);
        if (type.hasError()) {
          XLOGF(INFO, "IBDevice {}:{} GID[{}] {}, type unavailable: {}", name, port, index, gid, type.error());
          continue;
        }
        gidType = *type;
      }
#endif
      XLOGF(INFO, "IBDevice {}:{} GID[{}] {}, type {}, empty {}", name, port, index, gid, gidType, empty);
    }
    XLOGF(INFO, "IBDevice {}:{} GID table end, reason {}", name, port, reason);
  } catch (...) {
    // A diagnostic dump is best effort, including allocation/formatting failures.
  }
}

void IBDevice::dumpAllDevices(std::string_view reason) noexcept {
  try {
    XLOGF(INFO, "RDMA inventory begin, reason {}", reason);
    // IfAddrs::load() caches its first result. Diagnostics must query live data.
    ifaddrs *addresses = nullptr;
    if (getifaddrs(&addresses) == 0) {
      SCOPE_EXIT { freeifaddrs(addresses); };
      for (auto address = addresses; address; address = address->ifa_next) {
        if (!address->ifa_addr) {
          continue;
        }
        auto family = address->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) {
          continue;
        }
        const void *bytes =
            family == AF_INET
                ? static_cast<const void *>(&reinterpret_cast<sockaddr_in *>(address->ifa_addr)->sin_addr)
                : static_cast<const void *>(&reinterpret_cast<sockaddr_in6 *>(address->ifa_addr)->sin6_addr);
        char text[INET6_ADDRSTRLEN];
        if (inet_ntop(family, bytes, text, sizeof(text))) {
          XLOGF(INFO,
                "Network interface {}, addr {}, up {}",
                address->ifa_name,
                text,
                (address->ifa_flags & IFF_UP) != 0);
        }
      }
    } else {
      XLOGF(WARN, "RDMA inventory cannot query interface addresses, errno {}", errno);
    }

    int count = 0;
    auto list = ibv_get_device_list(&count);
    if (!list) {
      XLOGF(WARN, "RDMA inventory cannot enumerate devices, errno {}", errno);
      return;
    }
    SCOPE_EXIT { ibv_free_device_list(list); };
    for (int i = 0; i < count; ++i) {
      const auto name = ibv_get_device_name(list[i]);
      const IBDevice *managed = nullptr;
      for (const auto &device : all()) {
        if (device->name() == name) {
          managed = device.get();
          break;
        }
      }
      // Reuse managed contexts; briefly open other visible devices without PDs,
      // sockets, event registration, or changing the manager's device/zone maps.
      std::unique_ptr<ibv_context, decltype(&ibv_close_device)> temporary(nullptr, ibv_close_device);
      if (!managed) {
        temporary.reset(ibv_open_device(list[i]));
      }
      auto context = managed ? managed->context() : temporary.get();
      if (!context) {
        XLOGF(WARN, "RDMA inventory cannot open device {}, errno {}", name, errno);
        continue;
      }
      ibv_device_attr attr{};
      if (auto ret = ibv_query_device(context, &attr); ret != 0) {
        XLOGF(WARN, "RDMA inventory cannot query device {}, errno {}", name, ret);
        continue;
      }
      std::optional<uint32_t> driverId;
#if !HF3FS_HAVE_IBV_QUERY_GID_EX
      driverId = managed ? managed->gidDriverId() : queryGidDriverId(name);
      XLOGF_IF(WARN, !managed && !driverId, "{} cannot resolve GID ioctl driver ID; trying sysfs", name);
#endif
      XLOGF(INFO,
            "RDMA device {}, managed {}, firmware {}, vendor {}, hardware {}, ports {}",
            name,
            managed != nullptr,
            attr.fw_ver,
            attr.vendor_id,
            attr.hw_ver,
            attr.phys_port_cnt);
      for (unsigned port = 1; port <= attr.phys_port_cnt; ++port) {
        ibv_port_attr portAttr{};
        if (auto ret = ibv_query_port(context, port, &portAttr); ret != 0) {
          XLOGF(WARN, "RDMA inventory cannot query port {}:{}, errno {}", name, port, ret);
          continue;
        }
        XLOGF(INFO, "RDMA port {}:{}, {}", name, port, portAttr);
        if (managed) {
          auto configured = managed->ports().find(port);
          if (configured != managed->ports().end()) {
            XLOGF(INFO, "RDMA port {}:{} configured zones {}", name, port, fmt::join(configured->second.zones, ";"));
          }
        }
        dumpGidTable(context, name, driverId, port, portAttr, reason);
      }
    }
    XLOGF(INFO, "RDMA inventory end, reason {}, devices {}", reason, count);
  } catch (...) {
    // Diagnostics, including allocation and logging, must never escape.
  }
}

/* IBPort */
IBPort::IBPort(std::shared_ptr<const IBDevice> dev,
               uint8_t portNum,
               ibv_port_attr attr,
               std::optional<std::pair<ibv_gid, uint8_t>> rocev2Gid)
    : dev_(dev),
      portNum_(portNum),
      attr_(attr),
      rocev2Gid_(rocev2Gid) {
  XLOGF_IF(FATAL, (dev && !dev->ports().contains(portNum)), "IBDevice {} doesn't have port {}!", dev->name(), portNum);
  XLOGF_IF(FATAL, (dev && isRoCE() && !rocev2Gid_), "{}:{} doesn't find RoCE v2 GID", dev->name(), portNum);
}

/* IBManager */
void IBManager::close(std::unique_ptr<IBSocket> socket) { return instance().closeImpl(std::move(socket)); }

IBManager::IBManager() = default;
IBManager::~IBManager() { reset(); }

Result<Void> IBManager::startImpl(IBConfig config) {
  if (inited_) {
    return Void{};
  }
  SCOPE_EXIT {
    if (!inited_) {
      reset();
    }
  };

  static bool forkInited = false;
  if (!forkInited && config.fork_safe()) {
    auto ret = ibv_fork_init();
    if (ret < 0) {
      auto msg = fmt::format("ibv_fork_init failed {}", ret);
      XLOG(CRITICAL, msg);
      return makeError(RPCCode::kIBInitFailed, msg);
    }
    forkInited = true;
  }

  config_ = config;
  auto devices = IBDevice::openAll(config_);
  if (devices.hasError()) {
    XLOGF(ERR, "Failed to open all IBDevices, error {}", devices.error());
    return makeError(devices.error());
  } else if (devices->empty()) {
    if (config_.allow_no_usable_devices()) {
      XLOGF(WARN, "IBManager can't find available device!");
    } else {
      XLOGF(ERR, "IBManager can't find available device!");
      return makeError(RPCCode::kIBDeviceNotFound);
    }
  }

  devices_ = std::move(*devices);
  IBDevice::dumpAllDevices("startup");
  eventLoop_ = EventLoop::create();
  auto result = eventLoop_->start("IBManager");
  RETURN_ON_ERROR(result);

  socketManager_ = IBSocketManager::create();
  if (!socketManager_) {
    return makeError(RPCCode::kIBInitFailed, "Failed to create IBSocketManager");
  }
  RETURN_ON_ERROR(eventLoop_->add(socketManager_, (EPOLLIN | EPOLLOUT | EPOLLET)));

  devBgRunner_ = IBDevice::BackgroundRunner::create();
  if (!devBgRunner_) {
    return makeError(RPCCode::kIBInitFailed, "Failed to create IBDevice::BackgroundRunner");
  }
  RETURN_ON_ERROR(eventLoop_->add(devBgRunner_, (EPOLLIN | EPOLLOUT | EPOLLET)));

  for (const auto &dev : devices_) {
    auto handler = std::make_shared<IBDevice::AsyncEventHandler>(dev);
    RETURN_ON_ERROR(eventLoop_->add(handler, (EPOLLIN | EPOLLOUT | EPOLLET)));
    devEventHandlers_.push_back(handler);
    for (const auto &port : dev->ports()) {
      XLOGF_IF(FATAL, port.second.zones.empty(), "Zone is empty for port {}:{}", dev->name(), port.first);
      for (const auto &zone : port.second.zones) {
        if (zone != IBConfig::kUnknownZone) {
          zone2port_.emplace(zone, std::pair<IBDevice::Ptr, uint8_t>{dev, port.first});
        }
      }
      auto state = port.second.attr.rlock()->state;
      deviceCnt.set(state == IBV_PORT_ACTIVE || state == IBV_PORT_ACTIVE_DEFER ? 1 : -1,
                    getPortTags(*dev, port.first, port.second.zones));
    }
  }

  inited_ = true;
  return Void{};
}

void IBManager::reset() {
  inited_ = false;

  if (socketManager_) {
    socketManager_->stopAndJoin();
    socketManager_.reset();
  }
  if (eventLoop_) {
    eventLoop_->stopAndJoin();
    eventLoop_.reset();
  }

  devEventHandlers_.clear();
  devBgRunner_.reset();
  devices_.clear();
  zone2port_.clear();
}

void IBManager::closeImpl(IBSocket::Ptr socket) {
  if (socketManager_) {
    socketManager_->close(std::move(socket));
  }
}

}  // namespace hf3fs::net
