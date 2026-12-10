#include "common/net/TransportPool.h"

#include <algorithm>
#include <folly/Random.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"

namespace hf3fs::net {
namespace {

std::atomic<uint32_t> acceptedCount{};
std::atomic<uint32_t> connectedCount{};
monitor::ValueRecorder acceptedCountRecorder{"common.net.accepted_count"};
monitor::ValueRecorder connectedCountRecorder{"common.net.connected_count"};

}  // namespace

TransportSet::TransportSet(TransportSet &&other) noexcept
    : transports_(std::move(other.transports_)) {
  for (auto it = transports_.begin(); it != transports_.end(); ++it) {
    auto slot = devSlot(it->second.preferredIbDevId);
    ensureSize(slot, it->second.idx);
    idxToTransportByDev_[slot][it->second.idx] = it;
  }
  other.idxToTransportByDev_ = {};
}

TransportSet &TransportSet::operator=(TransportSet &&other) noexcept {
  if (this != &other) {
    transports_ = std::move(other.transports_);
    idxToTransportByDev_ = {};
    for (auto it = transports_.begin(); it != transports_.end(); ++it) {
      auto slot = devSlot(it->second.preferredIbDevId);
      ensureSize(slot, it->second.idx);
      idxToTransportByDev_[slot][it->second.idx] = it;
    }
    other.idxToTransportByDev_ = {};
  }
  return *this;
}

TransportPtr TransportSet::acquire(uint32_t idx, int8_t preferredIbDevId /* = -1 */) {
  auto slot = devSlot(preferredIbDevId);
  ensureSize(slot, idx);
  auto it = idxToTransportByDev_[slot][idx];
  return UNLIKELY(it == transports_.end()) ? nullptr : it->first;
}

void TransportSet::add(TransportPtr tr, uint32_t idx, int8_t preferredIbDevId /* = -1 */) {
  auto slot = devSlot(preferredIbDevId);
  ensureSize(slot, idx);
  int8_t normalizedDevId = (slot == 0) ? static_cast<int8_t>(-1) : static_cast<int8_t>(slot - 1);
  idxToTransportByDev_[slot][idx] =
      transports_.insert_or_assign(std::move(tr), SlotRef{normalizedDevId, idx}).first;
}

bool TransportSet::remove(TransportPtr tr) {
  auto it = transports_.find(tr);
  if (UNLIKELY(it == transports_.end())) {
    return false;
  }
  erase(it);
  return true;
}

uint32_t TransportSet::dropAll() {
  uint32_t removed{};
  for (auto it = transports_.begin(); it != transports_.end();) {
    it = erase(it);
    ++removed;
  }
  return removed;
}

uint32_t TransportSet::checkAll(Duration expiredTime) {
  uint32_t removed{};
  for (auto it = transports_.begin(); it != transports_.end();) {
    if (it->first->expired(expiredTime)) {
      it = erase(it);
      ++removed;
    } else {
      auto result = it->first->check();
      if (UNLIKELY(result.hasError())) {
        it = erase(it);
        ++removed;
      } else {
        ++it;
      }
    }
  }
  return removed;
}

void TransportSet::ensureSize(size_t slot, uint32_t idx) {
  auto &vec = idxToTransportByDev_[slot];
  auto size = vec.size();
  if (LIKELY(idx < size)) {
    return;
  }
  size = std::max<size_t>(size, kDefaultMaxConnections);
  while (size <= idx) {
    size *= 2;
  }
  vec.resize(size, transports_.end());
}

TransportSet::TransportMap::iterator TransportSet::erase(TransportMap::iterator it) {
  auto slot = devSlot(it->second.preferredIbDevId);
  auto idx = it->second.idx;
  auto &vec = idxToTransportByDev_[slot];
  if (idx < vec.size() && vec[idx] == it) {
    vec[idx] = transports_.end();
  }
  return transports_.erase(it);
}

TransportPool::~TransportPool() { dropConnections(true, true); }

void TransportPool::add(TransportPtr tr) {
  auto addr = tr->serverAddr();
  shards_.withLock(
      [&](Map &map) {
        auto &set = map[addr];
        set.add(std::move(tr), 0);
        if (addr.ip == 0) {
          acceptedCountRecorder.set(++acceptedCount);
        } else {
          connectedCountRecorder.set(++connectedCount);
        }
      },
      addr);
}

void TransportPool::remove(TransportPtr tr) {
  auto addr = tr->serverAddr();
  shards_.withLock(
      [&](Map &map) {
        auto &set = map[addr];
        bool succ = set.remove(std::move(tr));
        if (succ) {
          if (addr.ip == 0) {
            acceptedCountRecorder.set(--acceptedCount);
          } else {
            connectedCountRecorder.set(--connectedCount);
          }
        }
      },
      addr);
}

std::pair<TransportPtr, bool> TransportPool::get(Address addr,
                                                 IOWorker &io_worker,
                                                 int8_t preferredIbDevId /* = -1 */) {
  uint32_t idx = folly::Random::rand32() % config_.max_connections();
  int8_t effectiveDevId =
      (addr.isRDMA() && preferredIbDevId >= 0 && preferredIbDevId < static_cast<int8_t>(IBDevice::kMaxDeviceCnt))
          ? preferredIbDevId
          : static_cast<int8_t>(-1);

  // 1. try to find transport in thread local cache.
  auto &cached = (*tlsCache_)[TransportCacheKey{addr, idx, effectiveDevId}];
  auto transport = cached.lock();
  if (LIKELY(transport != nullptr && !transport->invalidated())) {
    return std::make_pair(std::move(transport), false);
  } else {
    transport = nullptr;
  }

  return shards_.withLock(
      [&](Map &map) {
        // 2. try to find transport in pool.
        auto &set = map[addr];
        transport = set.acquire(idx, effectiveDevId);
        if (LIKELY(transport != nullptr)) {
          cached = transport;
          return std::make_pair(std::move(transport), false);
        }

        // 3. create a new transport. still protected by mutex.
        transport = Transport::create(addr, io_worker, effectiveDevId);
        set.add(transport, idx, effectiveDevId);
        if (addr.ip == 0) {
          acceptedCountRecorder.set(++acceptedCount);
        } else {
          connectedCountRecorder.set(++connectedCount);
        }
        cached = transport;
        return std::make_pair(std::move(transport), true);
      },
      addr);
}

void TransportPool::dropConnections(bool dropAll /* = true */, bool dropIncome /* = false */) {
  if (dropAll) {
    uint32_t removeAccepted{};
    uint32_t removeConnected{};
    shards_.iterate([&](Map &map) {
      for (auto it = map.begin(); it != map.end();) {
        if (it->first.ip == 0 && !dropIncome) {
          ++it;  // skip incoming connections.
        } else {
          if (it->first.ip == 0) {
            removeAccepted += it->second.transports().size();
          } else {
            removeConnected += it->second.transports().size();
          }
          it = map.erase(it);
        }
      }
    });
    acceptedCountRecorder.set(acceptedCount -= removeAccepted);
    connectedCountRecorder.set(connectedCount -= removeConnected);
  }
}

void TransportPool::dropConnections(Address addr) {
  shards_.withLock(
      [&](Map &map) {
        auto it = map.find(addr);
        if (it == map.end()) {
          return;
        }
        auto removed = it->second.dropAll();
        if (addr.ip == 0) {
          acceptedCountRecorder.set(acceptedCount -= removed);
        } else {
          connectedCountRecorder.set(connectedCount -= removed);
        }
      },
      addr);
}

void TransportPool::checkConnections(Address addr, Duration expiredTime) {
  shards_.withLock(
      [&](Map &map) {
        auto it = map.find(addr);
        if (it == map.end()) {
          return;
        }
        auto removed = it->second.checkAll(expiredTime);
        if (addr.ip == 0) {
          acceptedCountRecorder.set(acceptedCount -= removed);
        } else {
          connectedCountRecorder.set(connectedCount -= removed);
        }
      },
      addr);
}

}  // namespace hf3fs::net
