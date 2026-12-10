#pragma once

#include <array>
#include <cstdint>
#include <folly/Likely.h>
#include <folly/ThreadLocal.h>
#include <map>
#include <vector>

#include "common/net/Transport.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/RobinHood.h"
#include "common/utils/Shards.h"

namespace hf3fs::net {

class IOWorker;

// A set of transports to same address for load balance, partitioned by optional PCIe-affine IB device id.
class TransportSet {
 public:
  static constexpr uint32_t kDefaultMaxConnections = 1;
  static constexpr size_t kNumDevSlots = IBDevice::kMaxDeviceCnt + 1;

  TransportSet() = default;
  TransportSet(TransportSet &&other) noexcept;
  TransportSet &operator=(TransportSet &&other) noexcept;
  TransportSet(const TransportSet &) = delete;
  TransportSet &operator=(const TransportSet &) = delete;

  // return a transport for the given connection slot and preferred IB device (-1 for any/host).
  TransportPtr acquire(uint32_t idx, int8_t preferredIbDevId = -1);

  // add a new transport to this set.
  void add(TransportPtr tr, uint32_t idx, int8_t preferredIbDevId = -1);

  // remove a transport from this set.
  bool remove(TransportPtr tr);

  // get all transports.
  auto &transports() { return transports_; }

  // check all transports.
  uint32_t checkAll(Duration expiredTime);

  // drop all transports.
  uint32_t dropAll();

 protected:
  struct SlotRef {
    int8_t preferredIbDevId = -1;
    uint32_t idx = 0;
  };
  using TransportMap = std::map<TransportPtr, SlotRef>;

  static size_t devSlot(int8_t preferredIbDevId) {
    if (preferredIbDevId >= 0 && preferredIbDevId < static_cast<int8_t>(IBDevice::kMaxDeviceCnt)) {
      return static_cast<size_t>(preferredIbDevId) + 1;
    }
    return 0;
  }

  void ensureSize(size_t slot, uint32_t idx);

  TransportMap::iterator erase(TransportMap::iterator it);

 private:
  TransportMap transports_{};
  std::array<std::vector<TransportMap::iterator>, kNumDevSlots> idxToTransportByDev_{};
};

struct TransportCacheKey {
  Address addr;
  uint32_t idx;
  int8_t preferredIbDevId = -1;
  bool operator==(const TransportCacheKey &o) const {
    return addr == o.addr && idx == o.idx && preferredIbDevId == o.preferredIbDevId;
  }
};

}  // namespace hf3fs::net

template <>
struct std::hash<hf3fs::net::TransportCacheKey> {
  auto operator()(const hf3fs::net::TransportCacheKey &key) const {
    size_t h = std::hash<hf3fs::net::Address>{}(key.addr);
    h ^= static_cast<size_t>(key.idx) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= static_cast<size_t>(static_cast<uint8_t>(key.preferredIbDevId)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
  }
};

namespace hf3fs::net {

// Maintain a map of addresses and transport.
class TransportPool {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(max_connections, TransportSet::kDefaultMaxConnections);
  };
  TransportPool(const Config &config)
      : config_(config) {}

  ~TransportPool();

  // add a transport into pool. [thread-safe]
  void add(TransportPtr tr);

  // remove a transport from pool. [thread-safe]
  void remove(TransportPtr tr);

  // get the transport corresponding to the specified address. [thread-safe]
  // the bool value in pair indicates whether connecting is required.
  std::pair<TransportPtr, bool> get(Address addr, IOWorker &io_worker, int8_t preferredIbDevId = -1);

  // drop all connections.
  void dropConnections(bool dropAll = true, bool dropIncome = false);

  // drop all connections to this addr.
  void dropConnections(Address addr);

  // drop connetions to peer.
  void checkConnections(Address addr, Duration expiredTime);

 private:
  const Config &config_;

  // sharding by address for better performance.
  constexpr static auto kShardsSize = 32u;
  using Map = robin_hood::unordered_map<Address, TransportSet>;
  Shards<Map, kShardsSize> shards_;

  // thread local cache for better performance.
  folly::ThreadLocal<robin_hood::unordered_map<TransportCacheKey, std::weak_ptr<Transport>>> tlsCache_;
};

}  // namespace hf3fs::net
