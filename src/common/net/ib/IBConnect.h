#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <folly/Overload.h>
#include <folly/container/BitIterator.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/lang/Bits.h>
#include <functional>
#include <infiniband/verbs.h>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "common/net/ib/IBDevice.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"

namespace hf3fs::net {

// Compact identity of a NIC (device name and port). Returns 0 for an unknown NIC.
inline uint64_t rdmaNicId(std::string_view devName, uint8_t port) {
  if (devName.empty()) {
    return 0;
  }
  auto id = folly::hash::hash_combine(folly::hash::fnv64_buf(devName.data(), devName.size()), port);
  return id == 0 ? 1 : id;
}

struct RDMAPath {
  uint64_t localNic;
  uint64_t remoteNic;

  bool operator==(const RDMAPath &) const = default;
};

// Temporary selection history for client connection retries.
struct RDMAConnectHistory {
  std::vector<uint64_t> timedOutNics;
  std::vector<RDMAPath> failedHandshakes;
};

struct RDMAPathPreference {
  std::optional<uint64_t> avoidLocalNic;
  std::optional<uint64_t> preferredRemoteNic;
  std::span<const uint64_t> occupiedRemoteNics;
  RDMAAffinity affinity;
};

struct IBDeviceInfo {
 public:
  struct PortInfo {
    SERDE_STRUCT_FIELD(port, uint8_t(0));
    SERDE_STRUCT_FIELD(zones, std::vector<std::string>());
    SERDE_STRUCT_FIELD(link_layer, uint8_t(IBV_LINK_LAYER_UNSPECIFIED));
  };

  SERDE_STRUCT_FIELD(dev, uint8_t(0));
  SERDE_STRUCT_FIELD(dev_name, std::string());
  SERDE_STRUCT_FIELD(ports, std::vector<PortInfo>());
};

struct IBQueryReq {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

struct IBQueryRsp {
  SERDE_STRUCT_FIELD(devices, std::vector<IBDeviceInfo>());

 public:
  struct Match {
    uint8_t remoteDev;
    std::string remoteDevName;
    uint8_t remotePort;
    IBDevice::Ptr localDev;
    uint8_t localPort;
    std::string zone;

    uint64_t localNicId() const { return rdmaNicId(localDev->name(), localPort); }
    uint64_t remoteNicId() const { return rdmaNicId(remoteDevName, remotePort); }
    RDMAPath path() const { return {localNicId(), remoteNicId()}; }

    std::string describe() const {
      if (zone.empty()) {
        return fmt::format("{{local {}:{} remote {}:{}}}", localDev->name(), localPort, remoteDevName, remotePort);
      } else {
        return fmt::format("{{local {}:{}, remote {}:{}, zone {}}}",
                           localDev->name(),
                           localPort,
                           remoteDevName,
                           remotePort,
                           zone);
      }
    }
  };
  // Select a (local, remote) NIC pair for a new connection.
  //
  // Matches are grouped by remote NIC and striped remote-NIC-major: connection slot i
  // targets the ((base + slot) % nic-count)-th remote NIC, so a pool with as many slots
  // as the server has NICs keeps one connection per remote NIC. `base` is a stable
  // per-address random offset to spread load across clients.
  //
  // `suppressed` (optional) deprioritizes recently-failed remote NICs (by rdmaNicId):
  // the first non-suppressed NIC starting from the slot's target is chosen; if all NICs
  // are suppressed, the slot's target is used anyway (never exclude entirely).
  Result<Match> selectDevice(const std::string &describe,
                             uint64_t base,
                             uint32_t slot,
                             const std::function<bool(uint64_t nicId)> &suppressed = {});

  // Keep the primary slot preference, then pick distinct local ports and prefer
  // different remote ports among equally healthy choices. A standby prefers an
  // unrepresented remote NIC and a different local port, with reuse as a fallback.
  // Returns an empty selection if every compatible pair is excluded.
  Result<std::vector<Match>> selectDevices(const std::string &describe,
                                           uint64_t base,
                                           uint32_t slot,
                                           size_t maxMatches,
                                           const std::function<bool(uint64_t nicId)> &suppressed = {},
                                           RDMAPathPreference preference = {},
                                           std::span<const RDMAPath> excludedPaths = {});

  // Backward-compatible helper: stripe by counter only.
  Result<Match> selectDevice(const std::string &describe, uint64_t counter) {
    return selectDevice(describe, counter, 0);
  }

  void findMatchDevices(const std::string &describe,
                        std::vector<IBQueryRsp::Match> &ibMatches,
                        std::vector<IBQueryRsp::Match> &roceMatches,
                        bool checkZone,
                        RDMAAffinity affinity = {});
};

struct IBConnectConfig {
  SERDE_STRUCT_FIELD(sl, uint8_t(0));
  SERDE_STRUCT_FIELD(traffic_class, uint8_t(0));
  SERDE_STRUCT_FIELD(gid_index, uint8_t(0));  // unused
  SERDE_STRUCT_FIELD(pkey_index, uint16_t(0));

  SERDE_STRUCT_FIELD(start_psn, uint32_t(0));
  SERDE_STRUCT_FIELD(min_rnr_timer, uint8_t(0));
  SERDE_STRUCT_FIELD(timeout, uint8_t(0));
  SERDE_STRUCT_FIELD(retry_cnt, uint8_t(0));
  SERDE_STRUCT_FIELD(rnr_retry, uint8_t(0));

  SERDE_STRUCT_FIELD(max_sge, uint32_t(0));
  SERDE_STRUCT_FIELD(max_rdma_wr, uint32_t(0));
  SERDE_STRUCT_FIELD(max_rdma_wr_per_post, uint32_t(0));
  SERDE_STRUCT_FIELD(max_rd_atomic, uint32_t(0));

  SERDE_STRUCT_FIELD(buf_size, uint32_t(0));
  SERDE_STRUCT_FIELD(send_buf_cnt, uint32_t(0));
  SERDE_STRUCT_FIELD(buf_ack_batch, uint32_t(0));
  SERDE_STRUCT_FIELD(buf_signal_batch, uint32_t(0));
  SERDE_STRUCT_FIELD(event_ack_batch, uint32_t(0));

  SERDE_STRUCT_FIELD(record_latency_per_peer, false);

 public:
  uint32_t qpAckBufs() const { return (send_buf_cnt + buf_ack_batch - 1) / buf_ack_batch + 4; }
  uint32_t qpMaxSendWR() const {
    return send_buf_cnt + qpAckBufs() + max_rdma_wr + 1 /* slot to send close msg */ + 1 /* slot to send check msg. */;
  }
  uint32_t qpMaxRecvWR() const { return send_buf_cnt + qpAckBufs() + 1 /* slot to recv close msg */; }
  uint32_t qpMaxCQEntries() const { return qpMaxSendWR() + qpMaxRecvWR(); }
};

struct IBConnectIBInfo {
  SERDE_STRUCT_FIELD(lid, uint16_t(0));

 public:
  static constexpr auto kType = IBV_LINK_LAYER_INFINIBAND;
};

struct IBConnectRoCEInfo {
  SERDE_STRUCT_FIELD(gid, ibv_gid{});

 public:
  static constexpr auto kType = IBV_LINK_LAYER_ETHERNET;
};

struct IBConnectInfo {
  SERDE_STRUCT_FIELD(hostname, std::string());
  SERDE_STRUCT_FIELD(dev, uint8_t(0));
  SERDE_STRUCT_FIELD(dev_name, std::string());
  SERDE_STRUCT_FIELD(port, uint8_t(0));

  SERDE_STRUCT_FIELD(mtu, uint8_t(0));
  SERDE_STRUCT_FIELD(qp_num, uint32_t(0));
  SERDE_STRUCT_FIELD(linklayer, (std::variant<IBConnectIBInfo, IBConnectRoCEInfo>()));

 public:
  auto getLinkerLayerType() const {
    return folly::variant_match(linklayer, [](auto &v) { return std::decay_t<decltype(v)>::kType; });
  }
};

struct IBConnectReq : IBConnectInfo {
  SERDE_STRUCT_FIELD(target_dev, uint8_t(0));
  SERDE_STRUCT_FIELD(target_devname, std::string());
  SERDE_STRUCT_FIELD(target_port, uint8_t(0));
  SERDE_STRUCT_FIELD(config, IBConnectConfig());
  // Zone the client's local NIC belongs to, negotiated with the server during
  // query/select (see IBQueryRsp::selectDevice). The server prefers this over
  // inferring the zone from the client's GID, so both sides pick a same-zone GID.
  // Empty when the client is old or the zone is unknown (or unusable locally, in which
  // case the client fell back to another GID), and the server then infers the zone from
  // the client GID.
  // NOTE: this field must stay at the very end of the wire record. The binary format only
  // tolerates missing/extra *trailing* fields, so any future field must likewise be
  // appended after this one — never inserted before it.
  SERDE_STRUCT_FIELD(zone, std::string());

 public:
  IBConnectReq()
      : IBConnectReq({}, 0, "", 0, {}) {}
  IBConnectReq(IBConnectInfo info,
               uint8_t target_dev,
               std::string target_devname,
               uint8_t target_port,
               IBConnectConfig config)
      : IBConnectInfo(info),
        target_dev(target_dev),
        target_devname(std::move(target_devname)),
        target_port(target_port),
        config(config) {}
};
static_assert(serde::SerializableToBytes<IBConnectReq> && serde::SerializableToJson<IBConnectReq>);

struct IBConnectRsp : IBConnectInfo {
  SERDE_STRUCT_FIELD(dummy, Void{});

 public:
  IBConnectRsp(IBConnectInfo info = {})
      : IBConnectInfo(info) {}
};
static_assert(serde::SerializableToBytes<IBConnectRsp> && serde::SerializableToJson<IBConnectRsp>);

}  // namespace hf3fs::net

template <>
struct hf3fs::serde::SerdeMethod<ibv_gid> {
  static constexpr std::string_view serdeTo(const ibv_gid &gid) {
    return std::string_view((const char *)&gid.raw[0], sizeof(ibv_gid::raw));
  }
  static Result<ibv_gid> serdeFrom(std::string_view s) {
    if (s.length() != sizeof(ibv_gid::raw)) {
      return makeError(StatusCode::kDataCorruption);
    } else {
      ibv_gid gid;
      memcpy(gid.raw, s.data(), s.length());
      return gid;
    }
  }
};
