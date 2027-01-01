#include "common/net/TransportPool.h"

#include <algorithm>
#include <folly/Random.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"
#include "common/net/IOWorker.h"
#include "common/net/Transport.h"
#include "common/serde/ClientContext.h"
#include "common/utils/Duration.h"

namespace hf3fs::net {
namespace {

std::atomic<uint32_t> incomeCount{};
std::atomic<uint32_t> outcomeCount{};

monitor::ValueRecorder incomeCountRecorder("common.net.transports",
                                           monitor::TagSet({{monitor::TagKey::kInstance, "income"}}),
                                           /*resetWhenCollect=*/false);

monitor::ValueRecorder outcomeCountRecorder("common.net.transports",
                                            monitor::TagSet({{monitor::TagKey::kInstance, "outcome"}}),
                                            /*resetWhenCollect=*/false);

monitor::CountRecorder incomeAddCountRecorder("common.net.transport_change",
                                              monitor::TagSet({{monitor::TagKey::kInstance, "income_add"}}));
monitor::CountRecorder incomeRemoveCountRecorder("common.net.transport_change",
                                                 monitor::TagSet({{monitor::TagKey::kInstance, "income_remove"}}));

monitor::CountRecorder outcomeAddCountRecorder("common.net.transport_change",
                                               monitor::TagSet({{monitor::TagKey::kInstance, "outcome_add"}}));
monitor::CountRecorder outcomeRemoveCountRecorder("common.net.transport_change",
                                                  monitor::TagSet({{monitor::TagKey::kInstance, "outcome_remove"}}));

folly::Logger debugLogger("common.net.debug");

// Lower bound of the per-address time slice used by the multi-address acquire.
constexpr Duration kMinFailoverSlice = 100_ms;
// Limit explicit retryable TCP failures independently of timeout retries.
constexpr uint32_t kMaxTcpConnectFailures = 3;

// Local-only provenance: RDMA also uses kConnectFailed for transient setup
// failures, so the code alone cannot identify exhausted TCP negotiation retries.
struct TcpConnectRetryExhausted {};

bool isTcpConnectRetryExhausted(const Status &error) {
  return error.code() == RPCCode::kConnectFailed && error.hasPayload() && error.payload<TcpConnectRetryExhausted>();
}

Status tcpConnectRetryExhausted(const Status &error) {
  return Status(RPCCode::kConnectFailed, error.message(), TcpConnectRetryExhausted{});
}

bool shouldRetryConnect(Address addr, const Status &error) {
  if (!addr.isRDMA()) {
    return error.code() == RPCCode::kConnectTimeout || error.code() == RPCCode::kTimeout ||
           error.code() == RPCCode::kConnectRetryable;
  }
  // RDMA negotiation/setup can fail transiently (e.g. the peer refuses a queued
  // request or a port is temporarily down). kIBDeviceNotFound also covers ports
  // that are temporarily inactive, so it remains retryable. Propagate exhausted
  // TCP negotiation retries without treating RDMA's own kConnectFailed as final.
  if (isTcpConnectRetryExhausted(error)) {
    return false;
  }
  switch (error.code()) {
    case RPCCode::kIBDeviceNotInitialized:
    case RPCCode::kInvalidAddr:
    case StatusCode::kInvalidArg:
    case StatusCode::kInvalidConfig:
      return false;
    default:
      return true;
  }
}

bool hasMultipleActiveLocalPorts() {
  if (!IBManager::initialized()) {
    return false;
  }
  bool found = false;
  for (const auto &device : IBDevice::all()) {
    for (const auto &[port, info] : device->ports()) {
      auto state = info.attr.rlock()->state;
      if (state == IBV_PORT_ACTIVE || state == IBV_PORT_ACTIVE_DEFER) {
        if (found) {
          return true;
        }
        found = true;
      }
    }
  }
  return false;
}

auto transportExpiredOrFailed(Transport &tr, Duration expiredTime) -> bool {
  if (tr.expired(expiredTime)) {
    return true;
  }
  if (auto addr = tr.serverAddr(); addr.isRDMA()) {
    return tr.check().hasError();
  }
  return false;
}

}  // namespace

// ===== TransportSet (unchanged logic from old TransportPool) =====

TransportPtr TransportSet::acquire(uint32_t idx) {
  ensureSize(idx);
  auto it = idxToTransport_[idx];
  return UNLIKELY(it == transports_.end()) ? nullptr : it->first;
}

TransportPtr TransportSet::add(TransportPtr tr, uint32_t idx) {
  ensureSize(idx);
  // If the slot is occupied by a different transport, remove the old one from
  // the set and return it, otherwise it would stay in transports_ forever
  // (unreachable from any slot) and leak the connection.
  TransportPtr displaced;
  auto old = idxToTransport_[idx];
  if (old != transports_.end() && old->first != tr) {
    displaced = old->first;
    transports_.erase(old);
    idxToTransport_[idx] = transports_.end();
  }
  auto [it, inserted] = transports_.try_emplace(std::move(tr), idx);
  if (!inserted && it->second != idx) {
    // The transport was already in the set at another slot: clear the stale
    // slot to avoid leaving a dangling iterator behind.
    ensureSize(it->second);
    if (idxToTransport_[it->second] == it) {
      idxToTransport_[it->second] = transports_.end();
    }
    it->second = idx;
  }
  idxToTransport_[idx] = it;
  return displaced;
}

std::optional<uint32_t> TransportSet::findAvailableSlot(uint32_t maxConnections) {
  if (UNLIKELY(maxConnections == 0)) {
    return std::nullopt;
  }
  ensureSize(maxConnections - 1);
  for (uint32_t idx = 0; idx < maxConnections; ++idx) {
    auto it = idxToTransport_[idx];
    if (it == transports_.end() || it->first->invalidated()) {
      return idx;
    }
  }
  return std::nullopt;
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
    if (transportExpiredOrFailed(*it->first, expiredTime)) {
      it = erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

void TransportSet::ensureSize(uint32_t idx) {
  auto size = idxToTransport_.size();
  if (LIKELY(idx < size)) {
    return;
  }
  while (size <= idx) {
    size *= 2;
  }
  idxToTransport_.resize(size, transports_.end());
}

TransportSet::TransportMap::iterator TransportSet::erase(TransportMap::iterator it) {
  ensureSize(it->second);
  if (idxToTransport_[it->second] == it) {
    idxToTransport_[it->second] = transports_.end();
  }
  return transports_.erase(it);
}

// ===== ConnectionManager =====

ConnectionManager::~ConnectionManager() { dropConnections(true, true); }

void ConnectionManager::stopAndJoin() {
  // Step 1: signal stop and wake all waiters.
  stopped_.store(true, std::memory_order_release);
  stateShards_.iterate([&](ConnStateMap &map) {
    for (auto &[addr, state] : map) {
      for (auto &waiter : state.waiters) {
        bool expected = false;
        if (waiter->fulfilled.compare_exchange_strong(expected, true)) {
          waiter->error = Status(RPCCode::kConnectFailed, "ConnectionManager stopping");
          waiter->baton.post();
        }
      }
      state.waiters.clear();
    }
  });

  // Step 2: wait for all in-flight async tasks to complete.
  while (pendingTasks_.load(std::memory_order_acquire) > 0) {
    std::this_thread::sleep_for(10ms);
  }
}

void ConnectionManager::addIncome(TransportPtr tr) {
  auto *ptr = reinterpret_cast<void *>(tr.get());
  auto fd = tr->fd();
  incomeShards_.withLock(
      [&](IncomeMap &map) {
        if (auto [it, succeed] = map.try_emplace(ptr, std::move(tr)); succeed) {
          if (logDebugInfo_) {
            FB_LOGF(debugLogger, DBG3, "ConnectionManager accept add fd={}", fd);
          }
          incomeCountRecorder.set(++incomeCount);
          incomeAddCountRecorder.addSample(1);
        }
      },
      ptr);
}

TransportPtr ConnectionManager::addOutcome(TransportPtr tr, uint32_t idx) {
  return addOutcome(std::move(tr), idx, nullptr);
}

TransportPtr ConnectionManager::addOutcome(TransportPtr tr, std::optional<uint32_t> slot, IBSocketRuntime *runtime) {
  auto addr = tr->endpoint();
  XLOGF_IF(DFATAL, addr.empty(), "addOutcome called with invalid address");
  TransportPtr displaced;
  TransportPtr redundant;
  TransportPtr published;
  outcomeShards_.withLock(
      [&](OutcomeMap &map) {
        auto maxConnections = std::max(config_.max_connections(), 1u);
        if ((slot && *slot >= maxConnections) ||
            (runtime && (stopped_.load(std::memory_order_acquire) || tr->invalidated() || !tr->ibSocket()->ready()))) {
          redundant = std::move(tr);
          return;
        }
        auto &set = map[addr];
        if (!slot) {
          slot = set.findAvailableSlot(maxConnections);
          if (!slot) {
            redundant = std::move(tr);
            return;
          }
        }
        auto idx = *slot;
        // Prefill and a failover-triggered connect loop may race for the same
        // empty slot. Keep whichever valid connection was published first so
        // a waiter is never handed a transport that another publisher displaces.
        if (auto existing = set.acquire(idx); existing && !existing->invalidated()) {
          published = std::move(existing);
          redundant = std::move(tr);
          return;
        }
        if (runtime) {
          if (!tr->enablePathFailureAttribution()) {
            redundant = std::move(tr);
            return;
          }
          auto nic = tr->ibSocket()->remoteNicId();
          runtime->setSlotNic(addr, idx, nic);
          runtime->markPathSuccess(addr, nic);
        }
        displaced = set.add(std::move(tr), idx);
        published = set.acquire(idx);
        if (displaced) {
          // Replaced an existing transport in the same slot: net count unchanged.
          outcomeRemoveCountRecorder.addSample(1);
        } else {
          ++outcomeCount;
        }
        outcomeCountRecorder.set(outcomeCount);
        outcomeAddCountRecorder.addSample(1);
      },
      addr);
  if (redundant) {
    XLOGF(DBG, "ConnectionManager: {} has no slot for transport {}", addr, redundant->describe());
    redundant->invalidate(/*logError=*/false);
  }
  if (displaced) {
    // Close the displaced transport instead of leaking it. NOTE: invalidate()
    // calls back into ConnectionManager::remove(), so it must be done outside
    // of the shard lock to avoid a deadlock.
    XLOGF(WARNING, "ConnectionManager: transport to {} displaced from slot {}, invalidating it", addr, *slot);
    displaced->invalidate(/*logError=*/false);
  }
  return published;
}

void ConnectionManager::remove(TransportPtr tr) {
  auto addr = tr->endpoint();
  if (addr.empty()) {
    auto *ptr = reinterpret_cast<void *>(tr.get());
    auto fd = tr->fd();
    incomeShards_.withLock(
        [&](IncomeMap &map) {
          auto it = map.find(ptr);
          if (it == map.end()) {
            return;
          }
          map.erase(it);
          if (logDebugInfo_) {
            FB_LOGF(debugLogger, DBG3, "ConnectionManager accept remove fd={}", fd);
          }
          incomeCountRecorder.set(--incomeCount);
          incomeRemoveCountRecorder.addSample(1);
        },
        ptr);
  } else {
    outcomeShards_.withLock(
        [&](OutcomeMap &map) {
          auto it = map.find(addr);
          if (it == map.end()) {
            return;
          }
          auto &set = it->second;
          bool succ = set.remove(std::move(tr));
          if (succ) {
            poolVersion_.fetch_add(1, std::memory_order_release);
            outcomeCountRecorder.set(--outcomeCount);
            outcomeRemoveCountRecorder.addSample(1);
          }
        },
        addr);
  }
}

void ConnectionManager::dropConnections(bool dropAll /* = true */, bool dropIncome /* = false */) {
  if (dropAll) {
    uint32_t removeOutcome{};
    outcomeShards_.iterate([&](OutcomeMap &map) {
      uint32_t removed{};
      for (auto &pair : map) {
        removed += pair.second.transports().size();
      }
      map.clear();
      if (removed != 0) {
        poolVersion_.fetch_add(1, std::memory_order_release);
        removeOutcome += removed;
      }
    });
    outcomeCountRecorder.set(outcomeCount -= removeOutcome);
    outcomeRemoveCountRecorder.addSample(removeOutcome);
    if (dropIncome) {
      uint32_t removeIncome{};
      incomeShards_.iterate([&](IncomeMap &map) {
        removeIncome += map.size();
        map.clear();
      });
      incomeCountRecorder.set(incomeCount -= removeIncome);
      incomeRemoveCountRecorder.addSample(removeIncome);
    }
  }
}

void ConnectionManager::dropConnections(Address addr) {
  if (addr.ipAndPort() == 0) {
    uint32_t removed{};
    incomeShards_.iterate([&](IncomeMap &map) {
      for (auto it = map.begin(); it != map.end();) {
        if (auto &tr = *it->second; tr.serverAddr() == addr) {
          ++removed;
          it = map.erase(it);
        } else {
          ++it;
        }
      }
    });
    incomeCountRecorder.set(incomeCount -= removed);
    incomeRemoveCountRecorder.addSample(removed);
  } else {
    uint32_t removed{};
    outcomeShards_.iterate([&](OutcomeMap &map) {
      uint32_t shardRemoved{};
      for (auto &[endpoint, set] : map) {
        if (endpoint.contains(addr)) {
          shardRemoved += set.dropAll();
        }
      }
      if (shardRemoved != 0) {
        poolVersion_.fetch_add(1, std::memory_order_release);
        removed += shardRemoved;
      }
    });
    outcomeCountRecorder.set(outcomeCount -= removed);
    outcomeRemoveCountRecorder.addSample(removed);
  }
}

void ConnectionManager::dropConnections(const AddressList &endpoint) {
  outcomeShards_.withLock(
      [&](OutcomeMap &map) {
        auto it = map.find(endpoint);
        if (it == map.end()) {
          return;
        }
        auto removed = it->second.dropAll();
        if (removed != 0) {
          poolVersion_.fetch_add(1, std::memory_order_release);
          outcomeCountRecorder.set(outcomeCount -= removed);
          outcomeRemoveCountRecorder.addSample(removed);
        }
      },
      endpoint);
}

void ConnectionManager::checkConnections(Address addr, Duration expiredTime) {
  uint32_t removed{};
  if (addr.ipAndPort() == 0) {
    incomeShards_.iterate([&](IncomeMap &map) {
      for (auto it = map.begin(); it != map.end();) {
        if (transportExpiredOrFailed(*it->second, expiredTime)) {
          ++removed;
          it = map.erase(it);
        } else {
          ++it;
        }
      }
    });
    incomeCountRecorder.set(incomeCount -= removed);
    incomeRemoveCountRecorder.addSample(removed);
  } else {
    outcomeShards_.iterate([&](OutcomeMap &map) {
      uint32_t shardRemoved{};
      for (auto &[endpoint, set] : map) {
        if (endpoint.contains(addr)) {
          shardRemoved += set.checkAll(expiredTime);
        }
      }
      if (shardRemoved != 0) {
        poolVersion_.fetch_add(1, std::memory_order_release);
        removed += shardRemoved;
      }
    });
    outcomeCountRecorder.set(outcomeCount -= removed);
    outcomeRemoveCountRecorder.addSample(removed);
  }
}

void ConnectionManager::checkConnections(const AddressList &endpoint, Duration expiredTime) {
  outcomeShards_.withLock(
      [&](OutcomeMap &map) {
        auto it = map.find(endpoint);
        if (it == map.end()) {
          return;
        }
        auto removed = it->second.checkAll(expiredTime);
        if (removed != 0) {
          poolVersion_.fetch_add(1, std::memory_order_release);
          outcomeCountRecorder.set(outcomeCount -= removed);
          outcomeRemoveCountRecorder.addSample(removed);
        }
      },
      endpoint);
}

std::vector<ConnectionManager::OutcomeTransportRef> ConnectionManager::snapshotOutcomeTransports() {
  std::vector<OutcomeTransportRef> snapshot;
  outcomeShards_.iterate([&](OutcomeMap &map) {
    for (auto &[addr, set] : map) {
      for (auto &[transport, idx] : set.transports()) {
        if (!transport->invalidated()) {
          snapshot.push_back({transport->serverAddr(), transport});
        }
      }
    }
  });
  return snapshot;
}

TransportPtr ConnectionManager::acquireOutcomeTransport(const OutcomeTransportRef &ref) {
  auto transport = ref.transport.lock();
  if (!transport || transport->invalidated() || transport->serverAddr() != ref.addr) {
    return nullptr;
  }
  return outcomeShards_.withLock(
      [&](OutcomeMap &map) -> TransportPtr {
        auto it = map.find(transport->endpoint());
        if (it == map.end() || transport->invalidated()) {
          return nullptr;
        }
        return it->second.transports().contains(transport) ? transport : nullptr;
      },
      transport->endpoint());
}

// ===== Address health (multi-address failover) =====

void ConnectionManager::markAddressFailure(Address addr) {
  if (UNLIKELY(addr.ipAndPort() == 0)) {
    return;
  }
  healthShards_.withLock(
      [&](HealthMap &map) {
        auto &health = map[addr];
        ++health.consecutiveFailures;
        health.lastFailure = RelativeTime::now();
      },
      addr);
}

void ConnectionManager::markAddressSuccess(Address addr) {
  healthShards_.withLock([&](HealthMap &map) { map.erase(addr); }, addr);
}

bool ConnectionManager::addressSuppressed(Address addr) {
  auto cooldown = config_.failover_cooldown();
  auto suppressed = healthShards_.withLock(
      [&](HealthMap &map) {
        auto it = map.find(addr);
        if (it == map.end()) {
          return false;
        }
        return it->second.consecutiveFailures > 0 && RelativeTime::now() < it->second.lastFailure + cooldown;
      },
      addr);
  // An RDMA negotiation shares its TCP reachability. The TCP attempt can finish
  // after a short RDMA waiter has left, so consult its recorded failure directly
  // rather than attributing the caller's slice timeout to the RDMA address.
  return suppressed || (addr.isRDMA() && addressSuppressed(addr.tcp()));
}

// ===== Connection acquisition =====

TransportPtr ConnectionManager::tryGetReadyFromPool(const AddressList &addr) {
  auto maxConnections = std::max(config_.max_connections(), 1u);
  auto start = folly::Random::rand32() % maxConnections;
  for (uint32_t k = 0; k < maxConnections; ++k) {
    if (auto transport = tryGetReadyFromPool(addr, (start + k) % maxConnections)) {
      return transport;
    }
  }
  return nullptr;
}

TransportPtr ConnectionManager::tryGetReadyHealthy(const AddressList &addr, IOWorker &ioWorker) {
  auto maxConnections = std::max(config_.max_connections(), 1u);
  auto start = folly::Random::rand32() % maxConnections;
  for (uint32_t k = 0; k < maxConnections; ++k) {
    auto transport = tryGetReadyFromPool(addr, (start + k) % maxConnections);
    if (transport && !ioWorker.transportPathSuspect(*transport)) {
      return transport;
    }
  }
  return nullptr;
}

TransportPtr ConnectionManager::tryGetReadyFromPool(const AddressList &addr, uint32_t idx) {
  // 1. Thread-local cache (fast path, no lock).
  auto &cache = *tlsCache_;
  auto version = poolVersion_.load(std::memory_order_acquire);
  if (cache.version != version) {
    cache.transports.clear();
    cache.version = version;
  }
  auto &cached = cache.transports[TransportCacheKey{addr, idx}];
  auto transport = cached.lock();
  if (LIKELY(transport != nullptr && !transport->invalidated())) {
    return transport;
  }

  // 2. Shared pool lookup (under shard lock).
  return outcomeShards_.withLock(
      [&](OutcomeMap &map) -> TransportPtr {
        auto it = map.find(addr);
        if (it == map.end()) {
          return nullptr;
        }
        auto &set = it->second;
        auto transport = set.acquire(idx);
        if (LIKELY(transport != nullptr && !transport->invalidated())) {
          cached = transport;
          return transport;
        }
        return nullptr;
      },
      addr);
}

uint32_t ConnectionManager::pickOutcomeSlot(const AddressList &addr) {
  auto maxConnections = std::max(config_.max_connections(), 1u);
  return outcomeShards_.withLock(
      [&](OutcomeMap &map) -> uint32_t {
        auto it = map.find(addr);
        if (it == map.end()) {
          return 0;
        }
        // Prefer filling an empty/invalidated slot; if all slots hold valid
        // transports, pick a random one and doConnect will reuse it.
        return it->second.findAvailableSlot(maxConnections).value_or(folly::Random::rand32() % maxConnections);
      },
      addr);
}

bool ConnectionManager::hasAvailableSlot(const AddressList &addr) {
  auto maxConnections = std::max(config_.max_connections(), 1u);
  return outcomeShards_.withLock(
      [&](OutcomeMap &map) {
        auto it = map.find(addr);
        if (it == map.end()) {
          return true;
        }
        return it->second.findAvailableSlot(maxConnections).has_value();
      },
      addr);
}

void ConnectionManager::startConnectIfIdle(const AddressList &addr, IOWorker &ioWorker, bool respectCooldown) {
  bool shouldStartConnect = stateShards_.withLock(
      [&](ConnStateMap &map) {
        if (stopped_.load(std::memory_order_acquire)) {
          return false;
        }
        auto it = map.find(addr);
        if (it != map.end() && it->second.state != ConnState::kIdle) {
          return false;
        }
        if (respectCooldown && addr.front().isRDMA() &&
            rdmaConnectRetries_.withLock(
                [&](RDMAConnectRetryMap &retries) {
                  auto retry = retries.find(addr);
                  return retry != retries.end() && retry->second.backgroundFailureAt &&
                         RelativeTime::now() - *retry->second.backgroundFailureAt < config_.failover_cooldown();
                },
                addr)) {
          return false;
        }
        map[addr].state = ConnState::kConnecting;
        pendingTasks_.fetch_add(1, std::memory_order_acq_rel);
        return true;
      },
      addr);
  if (shouldStartConnect) {
    connectLoop(addr, ioWorker, /*background=*/true).scheduleOn(&ioWorker.connExecutor_).start();
  }
}

void ConnectionManager::repairPathInBackground(const AddressList &addr, IOWorker &ioWorker) {
  if (!addr.front().isRDMA()) {
    return;
  }
  // Only worth a connect attempt if there is a free slot to put a healthy-path
  // connection in. Check both alias and endpoint cooldowns before starting a repair.
  if (hasAvailableSlot(addr) &&
      std::any_of(addr.begin(), addr.end(), [&](Address candidate) { return !addressSuppressed(candidate); })) {
    startConnectIfIdle(addr, ioWorker, /*respectCooldown=*/true);
  }
}

TransportPtr ConnectionManager::getReady(AddressList addr, IOWorker &ioWorker, bool respectCooldown) {
  auto transport = tryGetReadyHealthy(addr, ioWorker);
  if (transport) {
    return transport;
  }
  // Fall back to a path-suspect (but valid) transport rather than queueing the send,
  // and try to build a healthy-path replacement in the background.
  transport = tryGetReadyFromPool(addr);
  if (transport) {
    repairPathInBackground(addr, ioWorker);
    return transport;
  }

  if (stopped_.load(std::memory_order_acquire)) {
    return nullptr;
  }

  if (respectCooldown && std::all_of(addr.begin(), addr.end(), [&](Address a) { return addressSuppressed(a); })) {
    return nullptr;
  }

  // No ready transport. Trigger a background connect (fire-and-forget).
  // The sendAsync caller will get nullptr and retry later.
  startConnectIfIdle(addr, ioWorker, respectCooldown);
  return nullptr;
}

CoTryTask<TransportPtr> ConnectionManager::acquire(Address addr, IOWorker &ioWorker, Duration timeout, bool failFast) {
  return acquireEndpoint(addr, ioWorker, timeout, failFast);
}

CoTryTask<TransportPtr> ConnectionManager::acquireEndpoint(AddressList addr,
                                                           IOWorker &ioWorker,
                                                           Duration timeout,
                                                           bool failFast) {
  // Check if stopped.
  if (UNLIKELY(stopped_.load(std::memory_order_acquire))) {
    co_return makeError(Status(RPCCode::kConnectFailed, "ConnectionManager is stopping"));
  }

  // Fast path: already have a ready connection on a healthy path.
  auto transport = tryGetReadyHealthy(addr, ioWorker);
  if (transport) {
    co_return transport;
  }

  // A multi-address acquire must try sibling addresses before falling back to a
  // valid transport on a suspect path. If every slot is already occupied, a new
  // connect attempt would only rediscover and return that same suspect transport.
  if (failFast && !hasAvailableSlot(addr) && tryGetReadyFromPool(addr)) {
    if (auto ready = tryGetReadyHealthy(addr, ioWorker)) {
      co_return ready;
    }
    co_return makeError(Status(RPCCode::kConnectFailed, "only path-suspect transports are available"));
  }

  // Path-suspect fallback (single-address endpoints): a valid pooled transport on a
  // suppressed path is returned immediately instead of blocking the caller until a
  // healthy-path connection is established (which may take up to the full timeout if
  // reconnects keep failing while the pooled transport still works). A healthy-path
  // replacement is built in the background instead; the next acquire picks it up.
  // Multi-address acquires (failFast) skip this: they prefer trying a sibling address
  // on a healthy path first, and their per-address time slice is bounded.
  if (!failFast) {
    if (auto suspect = tryGetReadyFromPool(addr)) {
      repairPathInBackground(addr, ioWorker);
      co_return suspect;
    }
  }

  // Slow path: need to wait for a connection.
  auto entry = std::make_shared<WaiterEntry>();
  entry->failFast = failFast;
  entry->deadline = RelativeTime::now() + timeout;
  bool shouldStartConnect = false;
  bool shouldRepairPath = false;

  bool running = stateShards_.withLock(
      [&](ConnStateMap &map) {
        if (stopped_.load(std::memory_order_acquire)) {
          return false;
        }
        // Publication adds the transport to the pool before taking this lock
        // to wake waiters. Recheck here so we cannot miss the first READY while
        // the connect loop is still waiting for another candidate.
        transport = tryGetReadyHealthy(addr, ioWorker);
        if (!transport && !failFast) {
          transport = tryGetReadyFromPool(addr);
          shouldRepairPath = transport != nullptr;
        }
        if (transport) {
          return true;
        }
        auto &state = map[addr];
        state.waiters.insert(entry);
        if (state.state == ConnState::kIdle) {
          state.state = ConnState::kConnecting;
          shouldStartConnect = true;
        }
        // Reserve the timeout task and any new connect loop before stop can sweep the waiters.
        pendingTasks_.fetch_add(shouldStartConnect ? 2 : 1, std::memory_order_acq_rel);
        return true;
      },
      addr);
  if (!running) {
    co_return makeError(Status(RPCCode::kConnectFailed, "ConnectionManager is stopping"));
  }
  if (transport) {
    if (shouldRepairPath) {
      repairPathInBackground(addr, ioWorker);
    }
    co_return transport;
  }

  if (shouldStartConnect) {
    connectLoop(addr, ioWorker).scheduleOn(&ioWorker.connExecutor_).start();
  }

  // Schedule the timeout for this waiter.
  auto timeoutTask = [](WaiterEntryPtr e,
                        AddressList addr,
                        ConnectionManager &manager,
                        std::atomic<uint32_t> &pending,
                        const std::atomic<bool> &stopped) -> CoTask<void> {
    auto guard = folly::makeGuard([&pending] { pending.fetch_sub(1, std::memory_order_acq_rel); });
    // Poll with short intervals so stop() unblocks join() quickly instead of waiting
    // for the full timeout duration. The last sleep is clamped to the remaining time
    // so the timeout does not overshoot (multi-address acquire relies on accurate
    // per-address slices to preserve the total budget of the remaining addresses).
    auto deadline = e->deadline;
    while (true) {
      if (e->fulfilled.load(std::memory_order_acquire)) {
        co_return;  // already woken by connect success/failure: stop polling early
      }
      auto remaining = deadline - RelativeTime::now();
      if (remaining <= Duration::zero()) {
        break;
      }
      if (stopped.load(std::memory_order_acquire)) {
        co_return;
      }
      auto sleepMs = std::clamp<int64_t>(remaining.asMs().count(), 1, 100);
      co_await folly::coro::sleep(std::chrono::milliseconds(sleepMs));
    }
    bool expected = false;
    if (e->fulfilled.compare_exchange_strong(expected, true)) {
      e->error = Status(RPCCode::kConnectTimeout, "acquire connection timed out");
      manager.removeWaiter(addr, e);
      e->baton.post();
    }
    co_return;
  };
  timeoutTask(entry, addr, *this, pendingTasks_, stopped_).scheduleOn(&ioWorker.connExecutor_).start();

  // Wait for either connect success or timeout.
  co_await entry->baton;

  if (entry->error.has_value()) {
    // Last resort: a valid (but possibly path-suspect) pooled transport is better
    // than failing a single-address request. Multi-address callers must first try
    // the sibling addresses; the outer acquire performs fallback after a full round.
    if (!failFast) {
      if (auto fallback = tryGetReadyFromPool(addr)) {
        co_return fallback;
      }
    }
    co_return makeError(std::move(*entry->error));
  }

  if (entry->transport && !entry->transport->invalidated()) {
    if (failFast && ioWorker.transportPathSuspect(*entry->transport)) {
      co_return makeError(Status(RPCCode::kConnectFailed, "connected transport is path-suspect"));
    }
    co_return std::move(entry->transport);
  }
  co_return makeError(Status(RPCCode::kConnectFailed, "connection failed"));
}

CoTryTask<TransportPtr> ConnectionManager::acquire(AddressList addrs, IOWorker &ioWorker, Duration timeout) {
  if (UNLIKELY(addrs.empty())) {
    co_return makeError(Status(RPCCode::kSendFailed, "no valid address to acquire"));
  }
  if (std::all_of(addrs.begin(), addrs.end(), [](Address addr) { return addr.isRDMA(); })) {
    co_return co_await acquireEndpoint(std::move(addrs), ioWorker, timeout);
  }
  if (UNLIKELY(addrs.affinity.required)) {
    co_return makeError(StatusCode::kInvalidArg, "RDMA affinity requires an RDMA-only endpoint");
  }
  if (LIKELY(addrs.size() == 1)) {
    // Single-address endpoints do not need address failover.
    co_return co_await acquire(addrs.front(), ioWorker, timeout);
  }

  // Classify addresses by health. Suppressed addresses (recent failures) are
  // deprioritized but never excluded.
  folly::small_vector<Address, 4> candidates;
  folly::small_vector<Address, 4> suppressed;
  for (auto addr : addrs) {
    (addressSuppressed(addr) ? suppressed : candidates).push_back(addr);
  }

  // Fast path: reuse a ready connection on a healthy path to a healthy address,
  // in canonical order.
  for (auto addr : candidates) {
    if (auto transport = tryGetReadyHealthy(addr, ioWorker)) {
      co_return transport;
    }
  }
  candidates.insert(candidates.end(), suppressed.begin(), suppressed.end());

  // Retry addresses according to their transport's error policy. Non-retryable
  // failures are returned after trying the other addresses.
  // This list belongs to this acquire only; a later caller may retry every address.
  auto retryCandidates = candidates;
  uint32_t tcpFailures = 0;
  const auto deadline = RelativeTime::now() + timeout;
  auto lastError = Status(RPCCode::kConnectTimeout, "acquire connection timed out");
  while (true) {
    for (auto it = retryCandidates.begin(); it != retryCandidates.end();) {
      if (UNLIKELY(stopped_.load(std::memory_order_acquire))) {
        co_return makeError(Status(RPCCode::kConnectFailed, "ConnectionManager is stopping"));
      }
      auto remaining = deadline - RelativeTime::now();
      if (remaining <= Duration::zero()) {
        co_return makeError(std::move(lastError));
      }
      // Split the remaining time across addresses not yet tried in this round.
      auto leftInRound = retryCandidates.end() - it;
      auto slice = std::min(Duration(remaining / leftInRound), config_.failover_slice());
      slice = std::clamp(slice, std::min(kMinFailoverSlice, remaining), remaining);

      auto addr = *it;
      auto result = co_await acquire(addr, ioWorker, slice, /*failFast=*/true);
      if (result.hasValue()) {
        co_return std::move(result.value());
      }
      // Only connectLoop records failures. A slice timeout can race with a
      // successful connect and must not suppress the address by itself.
      XLOGF(INFO,
            "ConnectionManager: acquire {} of endpoint {} failed ({}), try next address",
            addr,
            addrs,
            result.error());
      lastError = std::move(result.error());
      // Fail-fast acquires can start a fresh connectLoop on each round. Keep
      // this limit across addresses/rounds, and do not count slice timeouts as
      // completed socket failures. A shared loop may report its final failure
      // as an already marked kConnectFailed; that still counts as one failure.
      if (addr.isTCP() && (lastError.code() == RPCCode::kConnectRetryable || isTcpConnectRetryExhausted(lastError)) &&
          ++tcpFailures >= kMaxTcpConnectFailures) {
        lastError = tcpConnectRetryExhausted(lastError);
        break;
      }
      if (shouldRetryConnect(addr, lastError)) {
        ++it;
      } else {
        it = retryCandidates.erase(it);
      }
    }

    // Check every address for an existing connection before returning or retrying.
    // Preserve the "suppression never excludes" contract, including addresses
    // whose connect attempt failed while another connection became available.
    for (auto fallbackAddr : candidates) {
      if (auto fallback = tryGetReadyFromPool(fallbackAddr)) {
        co_return fallback;
      }
    }
    auto left = deadline - RelativeTime::now();
    if (retryCandidates.empty() || tcpFailures >= kMaxTcpConnectFailures || left <= Duration::zero()) {
      break;
    }
    co_await folly::coro::sleep(std::min(Duration(100_ms), left).asMs());
  }
  co_return makeError(std::move(lastError));
}

CoTask<void> ConnectionManager::connectLoop(AddressList addr, IOWorker &ioWorker, bool background) {
  auto guard = folly::makeGuard([this] { pendingTasks_.fetch_sub(1, std::memory_order_acq_rel); });
  Duration maxWait = config_.connect_retry_max_wait();
  Duration maxRetryTime = config_.connect_retry_max_time();
  // Initial connect timeout comes from the configured tcp/rdma connect timeout.
  Duration connectTimeout =
      addr.front().isRDMA() ? ioWorker.config_.rdma_connect_timeout() : ioWorker.config_.tcp_connect_timeout();

  std::vector<Address> candidates(addr.begin(), addr.end());
  RDMAConnectHistory history;
  if (addr.front().isRDMA()) {
    auto maxAge = std::max(kRDMAConnectHistoryMaxAge, config_.failover_cooldown());
    history = rdmaConnectRetries_.withLock(
        [&](RDMAConnectRetryMap &retries) {
          auto it = retries.find(addr);
          if (it == retries.end()) {
            return RDMAConnectHistory{};
          }
          if (RelativeTime::now() - it->second.historyAt > maxAge) {
            retries.erase(it);
            return RDMAConnectHistory{};
          }
          return it->second.history;
        },
        addr);
  }
  auto startTime = RelativeTime::now();
  uint32_t tcpFailures = 0;
  bool firstRound = true;
  auto lastError = Status(RPCCode::kConnectTimeout, "connect retry budget exhausted");

  while (true) {
    // Check if stopped.
    if (stopped_.load(std::memory_order_acquire)) {
      break;
    }

    // Cap connect timeout by remaining retry budget.
    auto elapsed = RelativeTime::now() - startTime;
    auto remaining = maxRetryTime - elapsed;
    if (remaining <= Duration::zero()) {
      break;
    }
    auto thisTimeout = std::min(connectTimeout * candidates.size(), remaining);
    // Expire waiters and retire an empty loop under the same lock used by new
    // acquires. A later caller must either join live work or start a fresh loop;
    // an expired caller's deadline must never fail newly arrived waiters.
    bool hasWaiters = false;
    bool retire = stateShards_.withLock(
        [&](ConnStateMap &map) {
          auto it = map.find(addr);
          if (it == map.end()) {
            return true;
          }
          auto now = RelativeTime::now();
          auto earliestDeadline = now + thisTimeout;
          auto latestDeadline = now;
          auto &waiters = it->second.waiters;
          folly::small_vector<WaiterEntryPtr, 4> expired;
          for (const auto &waiter : waiters) {
            if (waiter->fulfilled.load(std::memory_order_acquire) || waiter->deadline <= now) {
              expired.push_back(waiter);
            } else {
              hasWaiters = true;
              earliestDeadline = std::min(earliestDeadline, waiter->deadline);
              latestDeadline = std::max(latestDeadline, waiter->deadline);
            }
          }
          for (const auto &waiter : expired) {
            waiters.erase(waiter);
            bool expected = false;
            if (waiter->fulfilled.compare_exchange_strong(expected, true)) {
              waiter->error = Status(RPCCode::kConnectTimeout, "acquire connection timed out");
              waiter->baton.post();
            }
          }
          if (!hasWaiters && !(background && firstRound)) {
            map.erase(it);
            return true;
          }
          if (addr.size() > 1 && hasWaiters) {
            // The first round gives short waiters a chance to reach a sibling.
            // Later rounds must let longer waiters finish a slow negotiation,
            // even while new short waiters keep joining. In-flight attempts are
            // not preempted by callers arriving after this snapshot.
            auto deadline = firstRound ? earliestDeadline : latestDeadline;
            thisTimeout = std::min(thisTimeout, deadline - now);
          }
          return false;
        },
        addr);
    if (retire) {
      co_return;
    }
    bool fastFailover = firstRound && hasWaiters;
    firstRound = false;

    // Attempt to connect with the current (exponentially growing) timeout.
    // Pick the target slot once so that the pool re-check in doConnect and the
    // final addOutcome refer to the same slot; otherwise a newly created
    // transport may displace a healthy one in another slot (connection leak).
    auto idx = pickOutcomeSlot(addr);
    std::optional<FailedStandby> failedStandby;
    auto result = co_await doConnect(addr,
                                     candidates,
                                     ioWorker,
                                     connectTimeout,
                                     thisTimeout,
                                     idx,
                                     fastFailover,
                                     hasWaiters ? ConnectMode::Foreground : ConnectMode::Background,
                                     &history,
                                     &failedStandby);

    if (result.hasValue()) {
      auto &[transport, isNew] = result.value();
      if (isNew) {
        auto *runtime = transport->isRDMA() ? &ioWorker.ibsocketRuntime_ : nullptr;
        transport = addOutcome(std::move(transport), idx, runtime);
        if (!transport) {
          continue;  // max_connections shrank while this connect was in flight
        }
      }
      if (addr.front().isRDMA()) {
        rdmaConnectRetries_.withLock([&](RDMAConnectRetryMap &retries) { retries.erase(addr); }, addr);
      }
      wakeWaitersSuccess(addr, std::move(transport));
      // Fill additional slots after the parallel attempts finish.
      if (addr.front().isRDMA() && config_.prefill_connections()) {
        co_await prefillConnections(addr, ioWorker, std::move(failedStandby));
      }
      co_return;
    }

    // Connect failed.
    lastError = std::move(result.error());
    if (addr.front().isTCP() && lastError.code() == RPCCode::kConnectRetryable &&
        ++tcpFailures >= kMaxTcpConnectFailures) {
      lastError = tcpConnectRetryExhausted(lastError);
    }
    if (candidates.empty() || (addr.front().isTCP() && !shouldRetryConnect(addr.front(), lastError))) {
      // Preserve the error message when a failure cannot be retried or the TCP
      // failure limit is reached. Do not sleep or retry after reaching the limit.
      wakeWaitersError(addr, std::move(lastError));
      co_return;
    }
    // Wake fail-fast waiters with the error so multi-address acquires can move on
    // to another address immediately instead of waiting out their time slice.
    wakeFailFastWaiters(addr, lastError);

    // Check if there are still waiters; if not, reset the state and exit.
    hasWaiters = false;
    stateShards_.withLock(
        [&](ConnStateMap &map) {
          auto it = map.find(addr);
          if (it == map.end()) {
            return;
          }
          if (it->second.waiters.empty()) {
            it->second.state = ConnState::kIdle;
            map.erase(it);
          } else {
            hasWaiters = true;
          }
        },
        addr);
    if (!hasWaiters) {
      co_return;
    }

    XLOGF(INFO,
          "ConnectionManager: connect to {} failed ({}), next timeout {}ms",
          addr,
          lastError,
          connectTimeout.asMs().count() * 2);

    // Brief pause before retrying to avoid busy-looping when connect fails immediately.
    co_await folly::coro::sleep(100_ms);

    // Exponential backoff: double the connect timeout for next attempt.
    connectTimeout = std::min(connectTimeout * 2, maxWait);
  }

  // Max retry time exceeded.
  XLOGF(WARNING,
        "ConnectionManager: giving up connecting to {} after {}ms (max {}ms)",
        addr,
        (RelativeTime::now() - startTime).asMs().count(),
        maxRetryTime.asMs().count());
  wakeWaitersError(addr, std::move(lastError));
}

CoTask<void> ConnectionManager::prefillConnections(AddressList addr,
                                                   IOWorker &ioWorker,
                                                   std::optional<FailedStandby> failedStandby) {
  // At most one prefill per address. A prefill stuck in the DOWN-NIC probe loop can
  // be long-lived, and every subsequent successful connectLoop (e.g. a failure-
  // triggered repair) would otherwise stack another prefill probing the same address.
  // The running prefill re-scans the slots on every iteration, so slots freed while
  // it is alive are already covered.
  bool started = prefillingShards_.withLock([&](PrefillingSet &set) { return set.insert(addr).second; }, addr);
  if (!started) {
    co_return;
  }
  auto prefillingGuard = folly::makeGuard(
      [this, addr] { prefillingShards_.withLock([&](PrefillingSet &set) { set.erase(addr); }, addr); });

  auto connectTimeout = ioWorker.config_.rdma_connect_timeout();
  auto maxRetryTime = config_.connect_retry_max_time();
  auto retryDeadline = RelativeTime::now() + maxRetryTime;
  Duration retryDelay = Duration::zero();  // set on first failure
  std::vector<Address> candidates(addr.begin(), addr.end());
  std::optional<uint32_t> retrySlot;
  RDMAConnectHistory history;
  while (true) {
    if (stopped_.load(std::memory_order_acquire)) {
      co_return;
    }
    auto remaining = retryDeadline - RelativeTime::now();
    if (remaining <= Duration::zero()) {
      XLOGF(INFO, "ConnectionManager: stop prefilling {} after retry budget {}", addr, maxRetryTime);
      co_return;
    }
    auto maxConnections = std::max(config_.max_connections(), 1u);
    bool anyValid = false;
    auto slot = outcomeShards_.withLock(
        [&](OutcomeMap &map) -> std::optional<uint32_t> {
          auto &set = map[addr];
          for (auto &[tr, idx] : set.transports()) {
            if (!tr->invalidated()) {
              anyValid = true;
              break;
            }
          }
          return set.findAvailableSlot(maxConnections);
        },
        addr);
    if (!slot.has_value()) {
      co_return;  // all slots hold valid transports
    }
    // No established connection remains: the endpoint may be gone, so stop retrying
    // here instead of probing a dead server forever. The next successful connectLoop
    // restarts prefill.
    if (!anyValid) {
      co_return;
    }
    if (candidates.empty()) {
      co_return;
    }
    if (slot != retrySlot) {
      retrySlot = slot;
      history.failedHandshakes.clear();
    }
    // An alias may repair TCP negotiation, but must not turn a target-NIC failure
    // into a successful connection on a different NIC before backoff/probing.
    auto previousFailure = std::exchange(failedStandby, std::nullopt);
    if (previousFailure) {
      ioWorker.ibsocketRuntime_.setSlotNic(addr, *slot, previousFailure->remoteNic);
    }
    auto result = previousFailure ? Result<std::pair<TransportPtr, bool>>(makeError(std::move(previousFailure->error)))
                                  : co_await doConnect(addr,
                                                       candidates,
                                                       ioWorker,
                                                       connectTimeout,
                                                       std::min(connectTimeout * candidates.size(), remaining),
                                                       *slot,
                                                       /*fastFailover=*/false,
                                                       ConnectMode::Prefill,
                                                       &history);
    if (result.hasError()) {
      XLOGF(INFO, "ConnectionManager: prefill connect to {} slot {} failed: {}", addr, *slot, result.error());

      auto code = result.error().code();
      if (code == RPCCode::kIBDeviceNotFound || code == RPCCode::kIBOpenPortFailed) {
        // Do not keep attempting QP setup against an explicitly unavailable NIC.
        // Drop any stale device list, wait one query-cache interval, then probe with
        // a fresh IBConnect::query. If the NIC is still DOWN it is absent from that
        // response and no connection is attempted against it; if it is UP again,
        // normal slot selection reconnects it.
        auto targetNic = ioWorker.ibsocketRuntime_.slotNic(addr, *slot);
        if (targetNic == 0) {
          XLOGF(INFO, "ConnectionManager: stop prefilling {} because failed slot {} has no remote NIC", addr, *slot);
          co_return;
        }
        auto tcpAddrs = addr.tcp();
        size_t probeAddress = 0;
        XLOGF(INFO,
              "ConnectionManager: switch {} slot {} remote NIC {} to status probing after error {}",
              addr,
              *slot,
              targetNic,
              result.error());
        while (!stopped_.load(std::memory_order_acquire) && tryGetReadyFromPool(addr)) {
          auto probeInterval = std::max(ioWorker.config_.ibsocket().query_cache_ttl(), Duration(100_ms));
          auto probeAt = RelativeTime::now() + probeInterval;
          while (!stopped_.load(std::memory_order_acquire)) {
            auto left = probeAt - RelativeTime::now();
            if (left <= Duration::zero()) {
              break;
            }
            co_await folly::coro::sleep(std::min(Duration(100_ms), left).asMs());
          }
          if (stopped_.load(std::memory_order_acquire)) {
            co_return;
          }
          // Acquiring a TCP connection alone cannot fail over after an RPC
          // error. Probe each alias explicitly and retain progress when one
          // unresponsive alias consumes this round's entire probe budget.
          auto probeDeadline = RelativeTime::now() + connectTimeout;
          std::optional<bool> active;
          for (size_t tried = 0; tried < tcpAddrs.size(); ++tried) {
            auto left = probeDeadline - RelativeTime::now();
            if (left <= Duration::zero() || stopped_.load(std::memory_order_acquire)) {
              break;
            }
            auto current = probeAddress;
            auto tcpAddr = tcpAddrs[current];
            probeAddress = (current + 1) % tcpAddrs.size();
            auto tcpTransport = co_await ioWorker.acquireTransport(tcpAddr, left);
            if (tcpTransport.hasError()) {
              XLOGF(INFO,
                    "ConnectionManager: remote NIC probe TCP acquisition for {} via {} failed: {}",
                    addr,
                    tcpAddr,
                    tcpTransport.error());
              continue;
            }
            left = probeDeadline - RelativeTime::now();
            if (left <= Duration::zero()) {
              break;
            }
            auto tcpCtx = serde::ClientContext(*tcpTransport, tcpAddr);
            auto probe = co_await IBSocket::probeRemoteNic(tcpCtx, left, ioWorker.ibsocketRuntime_, targetNic, addr);
            if (probe.hasError()) {
              XLOGF(INFO, "ConnectionManager: remote NIC probe for {} via {} failed: {}", addr, tcpAddr, probe.error());
              continue;
            }
            // A successful response is authoritative, even if the NIC is still
            // absent. Prefer this responsive alias for the next probe round.
            probeAddress = current;
            active = *probe;
            break;
          }
          if (!active.has_value()) {
            continue;
          }
          if (!*active) {
            XLOGF(DBG, "ConnectionManager: remote NIC {} for {} remains DOWN", targetNic, addr);
            continue;
          }
          XLOGF(INFO, "ConnectionManager: remote NIC {} for {} is UP again", targetNic, addr);
          ioWorker.ibsocketRuntime_.markPathSuccess(addr, targetNic);
          break;
        }
        if (!tryGetReadyFromPool(addr)) {
          co_return;
        }
        // DOWN-state waiting is status probing, not active connection retry time.
        // Give transient connection attempts a fresh budget once the probe runs.
        retryDeadline = RelativeTime::now() + maxRetryTime;
        retryDelay = Duration::zero();
        history.failedHandshakes.clear();
        continue;
      }

      // Retry transient failures at a low frequency within connect_retry_max_time.
      // Exponential backoff caps the probe rate.
      //
      // The first delay is at least the path failover cooldown: a remote-path failure
      // is suppressed for that period, and retrying earlier would divert the slot to
      // an already-healthy NIC, creating a duplicate connection there.
      if (retryDelay <= Duration::zero()) {
        retryDelay = std::max(ioWorker.config_.ibsocket().path_failover_cooldown(), Duration(100_ms));
      } else {
        retryDelay = std::min(retryDelay * 2, config_.connect_retry_max_wait());
      }
      remaining = retryDeadline - RelativeTime::now();
      if (remaining <= Duration::zero()) {
        co_return;
      }
      auto retryAt = RelativeTime::now() + std::min(retryDelay, remaining);
      while (!stopped_.load(std::memory_order_acquire)) {
        auto left = retryAt - RelativeTime::now();
        if (left <= Duration::zero()) {
          break;
        }
        co_await folly::coro::sleep(std::min(Duration(100_ms), left).asMs());
      }
      continue;
    }
    auto &[transport, isNew] = result.value();
    if (isNew) {
      if (*slot >= std::max(config_.max_connections(), 1u)) {
        transport->invalidate(/*logError=*/false);
        co_return;
      }
      XLOGF(INFO, "ConnectionManager: prefilled connection to {} at slot {}", addr, *slot);
      if (!addOutcome(std::move(transport), *slot, &ioWorker.ibsocketRuntime_)) {
        co_return;
      }
    }
    retrySlot.reset();
    retryDelay = Duration::zero();  // reset backoff after a success
  }
}

CoTryTask<TransportPtr> ConnectionManager::connectLocalPorts(const AddressList &endpoint,
                                                             Address addr,
                                                             IOWorker &ioWorker,
                                                             Duration timeout,
                                                             uint32_t slot,
                                                             bool &rdmaSetupStarted,
                                                             RDMAConnectHistory &history,
                                                             std::optional<FailedStandby> &failedStandby) {
  auto deadline = SteadyClock::now() + timeout;
  auto tcp = co_await ioWorker.acquireTransport(addr.tcp(), timeout);
  CO_RETURN_ON_ERROR(tcp);
  auto tcpCtx = serde::ClientContext(*tcp, addr.tcp());
  auto &runtime = ioWorker.ibsocketRuntime_;
  auto &config = ioWorker.config_.ibsocket();
  auto query = co_await IBSocket::queryDevices(tcpCtx, deadline, runtime, endpoint, config.query_cache_ttl());
  CO_RETURN_ON_ERROR(query);
  rdmaSetupStarted = true;

  auto base = runtime.deviceSelectorBase(endpoint);
  auto &timedOutNics = history.timedOutNics;
  auto &failedHandshakes = history.failedHandshakes;
  auto suppressed = [&](uint64_t nic) {
    return runtime.isPathSuppressed(endpoint, nic, config.path_failover_cooldown()) ||
           std::ranges::find(timedOutNics, nic) != timedOutNics.end();
  };
  auto description = fmt::format("RDMA connection to {}", endpoint);
  RDMAPathPreference preference;
  preference.affinity = endpoint.affinity;
  auto select = [&] {
    return query->selectDevices(description, base, slot, 2, suppressed, preference, failedHandshakes);
  };
  auto matches = select();
  if (matches && !timedOutNics.empty() && (matches->empty() || suppressed(matches->front().remoteNicId()))) {
    timedOutNics.clear();
    matches = select();
  }
  if (matches && matches->empty()) {
    failedHandshakes.clear();
    matches = select();
  }
  auto invalidateQuery = [&] {
    auto key = endpoint.tcp();
    runtime.queryCache.withLock([&](auto &cache) { cache.erase(key); }, key);
  };
  if (!matches) {
    invalidateQuery();
    co_return makeError(std::move(matches.error()));
  }

  struct Attempt {
    RDMAPath path;
    bool remoteConnectFailed;
    bool dataPathFailed;
    Result<TransportPtr> transport;
  };
  auto connect = [&](IBQueryRsp::Match match) -> CoTask<Attempt> {
    auto path = match.path();
    auto tr = Transport::create(addr, ioWorker, endpoint);
    if (!tr) {
      co_return Attempt{path, false, false, makeError(RPCCode::kInvalidAddr, "failed to create RDMA transport")};
    }
    tr->deferPathFailureAttribution();
    bool remoteConnectFailed = false;
    auto result = co_await tr->ibSocket()->connectSelected(tcpCtx, match, deadline, &remoteConnectFailed);
    bool dataPathFailed = !result && tr->ibSocket()->remoteNicId() != 0;
    if (result) {
      result = ioWorker.eventLoopPool_.add(tr, (EPOLLIN | EPOLLOUT | EPOLLET), true);
      if (result) {
        result = co_await tr->waitForRDMAReady(Duration(deadline - SteadyClock::now()));
        if (!result) {
          dataPathFailed = true;
          tr->invalidate(/*logError=*/false);
        }
      }
    }
    if (!result) {
      co_return Attempt{path, remoteConnectFailed, dataPathFailed, makeError(std::move(result.error()))};
    }
    co_return Attempt{path, false, false, std::move(tr)};
  };

  Status lastError(RPCCode::kConnectFailed, "no RDMA connection became ready");
  folly::small_vector<uint64_t, 2> readyNics;
  folly::small_vector<uint64_t, 4> failedRemoteNics, timedOutRemoteNics;
  std::optional<FailedStandby> rejectedStandby;
  bool queryCacheStale = false;
  TransportPtr published;
  auto connectMatches = [&](std::vector<IBQueryRsp::Match> candidates) -> CoTask<bool> {
    folly::coro::AsyncScope scope;
    std::vector<CoTask<Attempt>> tasks;
    for (auto &match : candidates) {
      tasks.push_back(connect(std::move(match)));
    }
    auto results = folly::coro::makeUnorderedTryAsyncGenerator(scope, std::move(tasks));
    bool dataPathFailed = false;
    while (auto result = co_await results.next()) {
      if (result->hasException()) {
        lastError = Status(RPCCode::kConnectFailed, result->exception().what().toStdString());
        continue;
      }
      auto &[path, remoteConnectFailed, failedAfterNegotiation, transport] = result->value();
      auto nic = path.remoteNic;
      if (!transport) {
        lastError = std::move(transport.error());
        auto code = lastError.code();
        if (failedAfterNegotiation) {
          dataPathFailed = true;
          failedHandshakes.push_back(path);
        } else if (remoteConnectFailed) {
          failedRemoteNics.push_back(nic);
          rejectedStandby = FailedStandby{nic, lastError};
          queryCacheStale |= code == RPCCode::kIBDeviceNotFound || code == RPCCode::kIBOpenPortFailed;
        } else if (code == RPCCode::kConnectTimeout || code == RPCCode::kTimeout) {
          timedOutRemoteNics.push_back(nic);
        }
        continue;
      }

      // Record a working data path even if another result already filled the pool.
      readyNics.push_back(nic);
      if (!published) {
        markAddressSuccess(addr);
        markAddressSuccess(addr.tcp());
      }
      if (!published || published->invalidated() || config_.prefill_connections() ||
          ioWorker.transportPathSuspect(*published)) {
        if (auto ready = addOutcome(std::move(*transport), std::nullopt, &runtime)) {
          wakeWaitersSuccess(endpoint, ready, /*roundFinished=*/false);
          published = std::move(ready);
        }
      } else {
        (*transport)->invalidate(/*logError=*/false);
      }
    }
    co_await scope.joinAsync();
    co_return dataPathFailed;
  };

  folly::small_vector<RDMAPath, 2> firstWave;
  for (const auto &match : *matches) {
    firstWave.push_back(match.path());
  }
  auto dataPathFailed = co_await connectMatches(std::move(*matches));
  if (readyNics.empty() && dataPathFailed && !stopped_.load(std::memory_order_acquire) &&
      SteadyClock::now() < deadline) {
    // Try other pairs within the remaining address budget. History also retains
    // the failed handshakes when this wave uses all of the time.
    auto excluded = failedHandshakes;
    excluded.insert(excluded.end(), firstWave.begin(), firstWave.end());
    auto alternate = query->selectDevices(description, base, slot, 2, suppressed, preference, excluded);
    if (alternate && !alternate->empty()) {
      co_await connectMatches(std::move(*alternate));
    }
  }

  for (auto nic : failedRemoteNics) {
    if (std::ranges::find(readyNics, nic) == readyNics.end()) {
      runtime.markPathFailure(endpoint, nic);
    }
  }
  if (queryCacheStale) {
    invalidateQuery();
  }
  if (rejectedStandby && std::ranges::find(readyNics, rejectedStandby->remoteNic) == readyNics.end()) {
    failedStandby = std::move(rejectedStandby);
  }
  if (published && !published->invalidated()) {
    co_return published;
  }
  if (auto existing = tryGetReadyFromPool(endpoint)) {
    co_return existing;
  }
  for (auto nic : timedOutRemoteNics) {
    if (std::ranges::find(timedOutNics, nic) == timedOutNics.end()) {
      timedOutNics.push_back(nic);
    }
  }
  co_return makeError(std::move(lastError));
}

CoTryTask<std::pair<TransportPtr, bool>> ConnectionManager::doConnect(const AddressList &endpoint,
                                                                      std::vector<Address> &candidates,
                                                                      IOWorker &ioWorker,
                                                                      Duration connectTimeout,
                                                                      Duration roundTimeout,
                                                                      uint32_t idx,
                                                                      bool fastFailover,
                                                                      ConnectMode mode,
                                                                      RDMAConnectHistory *history,
                                                                      std::optional<FailedStandby> *failedStandby) {
  if (auto existing = tryGetReadyFromPool(endpoint, idx)) {
    co_return std::make_pair(std::move(existing), false);
  }

  // A single loop owns the endpoint's connection attempt. TCP negotiation
  // addresses may fail over without creating independent RDMA pools or waiters.
  std::stable_partition(candidates.begin(), candidates.end(), [&](Address addr) { return !addressSuppressed(addr); });
  const auto deadline = RelativeTime::now() + roundTimeout;
  auto remaining = roundTimeout;
  const bool preserveNic = mode == ConnectMode::Prefill;
  // Capture the original allocation before permanent failures remove candidates.
  // A full round can lose a little time between attempts to timer/scheduling
  // overhead. Tolerate at most 1% (capped at 10ms) for address-failure attribution
  // only; the actual deadline and NIC-failure policy remain unchanged.
  const bool fullRoundBudget = roundTimeout >= connectTimeout * candidates.size();
  const auto attributionSlack = std::min(10_ms, Duration(connectTimeout / 100));
  auto lastError = Status(RPCCode::kConnectTimeout, "connect attempt timed out");
  bool attemptedRDMASetup = false;
  folly::small_vector<uint64_t, 2> occupiedRemoteNics;
  RDMAPathPreference preference;
  if (endpoint.front().isRDMA()) {
    auto maxConnections = std::max(config_.max_connections(), 1u);
    outcomeShards_.withLock(
        [&](OutcomeMap &map) {
          if (auto it = map.find(endpoint); it != map.end()) {
            for (const auto &[transport, slot] : it->second.transports()) {
              if (slot < maxConnections && !transport->invalidated()) {
                const auto *ib = transport->ibSocket();
                if (!preference.avoidLocalNic) {
                  preference.avoidLocalNic = ib->localNicId();
                }
                occupiedRemoteNics.push_back(ib->remoteNicId());
              }
            }
          }
        },
        endpoint);
    preference.occupiedRemoteNics = occupiedRemoteNics;
    if (preference.avoidLocalNic) {
      if (auto previousNic = ioWorker.ibsocketRuntime_.slotNic(endpoint, idx); previousNic != 0) {
        preference.preferredRemoteNic = previousNic;
      }
    }
  }
  const bool tryLocalPorts =
      history && failedStandby && occupiedRemoteNics.empty() && endpoint.front().isRDMA() &&
      hasMultipleActiveLocalPorts() &&
      prefillingShards_.withLock([&](auto &set) { return set.insert(endpoint).second; }, endpoint);
  auto guard = folly::makeGuard([&] {
    if (tryLocalPorts) {
      prefillingShards_.withLock([&](auto &set) { set.erase(endpoint); }, endpoint);
    }
  });
  for (auto it = candidates.begin(); it != candidates.end();) {
    if (remaining <= Duration::zero() || stopped_.load(std::memory_order_acquire)) {
      // Preserve progress if the shared budget ended before every address got
      // an attempt. AddressList itself is canonical and cannot encode a cursor.
      std::rotate(candidates.begin(), it, candidates.end());
      break;
    }
    auto addr = *it;
    auto timeout = std::min(connectTimeout, remaining);
    bool sliceClipped = false;
    // Waiting callers share the remaining budget between candidates so one
    // unresponsive NIC cannot consume the whole acquire. Background work can
    // give each address its full allowance within the shared retry deadline.
    if (endpoint.size() > 1 && mode == ConnectMode::Foreground) {
      timeout = std::min(timeout, Duration(remaining / (candidates.end() - it)));
      if (fastFailover) {
        auto slice = config_.failover_slice();
        timeout = std::min(timeout, slice);
        sliceClipped = std::max(slice, std::min(kMinFailoverSlice, connectTimeout)) < connectTimeout;
      }
      timeout = std::clamp(timeout, std::min({kMinFailoverSlice, connectTimeout, remaining}), remaining);
    }
    bool shortTimeout = endpoint.size() > 1 && timeout < connectTimeout &&
                        (!fullRoundBudget || sliceClipped || connectTimeout - timeout > attributionSlack);
    bool rdmaSetupStarted = false;
    if (tryLocalPorts) {
      failedStandby->reset();
      auto result = co_await connectLocalPorts(endpoint,
                                               addr,
                                               ioWorker,
                                               timeout,
                                               idx,
                                               rdmaSetupStarted,
                                               *history,
                                               *failedStandby);
      if (result) {
        co_return std::make_pair(std::move(*result), false);
      }
      lastError = std::move(result.error());
    } else if (auto transport = Transport::create(addr, ioWorker, endpoint)) {
      auto readyDeadline = SteadyClock::now() + timeout;
      if (addr.isRDMA()) {
        transport->deferPathFailureAttribution();
      }
      auto result = co_await transport->connect(addr,
                                                timeout,
                                                ioWorker.ibsocketRuntime_,
                                                idx,
                                                &rdmaSetupStarted,
                                                history,
                                                preference,
                                                /*trackConnectRPCTimeouts=*/!preserveNic);
      bool dataPathFailed = !result && addr.isRDMA() && transport->ibSocket()->remoteNicId() != 0;
      if (result.hasValue()) {
        result = ioWorker.eventLoopPool_.add(transport, (EPOLLIN | EPOLLOUT | EPOLLET), transport->isRDMA());
        if (result && addr.isRDMA()) {
          auto readyTimeout = endpoint.size() == 1 ? timeout : Duration(readyDeadline - SteadyClock::now());
          result = co_await transport->waitForRDMAReady(readyTimeout);
          if (!result) {
            dataPathFailed = true;
            transport->invalidate(/*logError=*/false);
          }
        }
      }
      if (result.hasValue()) {
        markAddressSuccess(addr);
        if (addr.isRDMA()) {
          // Negotiation may reuse a pooled TCP connection whose earlier RPC
          // timed out. This successful handshake also proves that alias works.
          markAddressSuccess(addr.tcp());
        }
        co_return std::make_pair(std::move(transport), true);
      }
      if (history && dataPathFailed) {
        auto *ib = transport->ibSocket();
        history->failedHandshakes.push_back({ib->localNicId(), ib->remoteNicId()});
      }
      lastError = std::move(result.error());
    } else {
      lastError = Status(RPCCode::kInvalidAddr, "failed to create transport");
    }
    attemptedRDMASetup |= rdmaSetupStarted;
    auto code = lastError.code();
    // A clipped query timeout and failures after device selection are not
    // enough to mark this negotiation address down.
    bool clippedTimeout = shortTimeout && (code == RPCCode::kConnectTimeout || code == RPCCode::kTimeout);
    if (!clippedTimeout && !rdmaSetupStarted) {
      markAddressFailure(addr);
    }
    XLOGF(INFO, "ConnectionManager: connect {} of endpoint {} failed: {}", addr, endpoint, lastError);
    // A NIC failure must reach prefill's backoff/probe logic. Trying another TCP
    // alias after suppression could silently fill this slot on an existing NIC.
    if (preserveNic && rdmaSetupStarted) {
      co_return makeError(std::move(lastError));
    }
    // Exhausting one TCP acquire's retries must not permanently remove a
    // prefill alias: a listener can recover during the next backoff. Foreground
    // acquires still return the exhausted error promptly; permanent negotiation
    // errors before NIC setup continue to exclude the candidate in every mode.
    if (shouldRetryConnect(addr, lastError) || (preserveNic && isTcpConnectRetryExhausted(lastError))) {
      ++it;
    } else {
      it = candidates.erase(it);
    }
    remaining = deadline - RelativeTime::now();
  }
  if (mode != ConnectMode::Prefill && attemptedRDMASetup && history && !stopped_.load(std::memory_order_acquire)) {
    auto now = RelativeTime::now();
    rdmaConnectRetries_.withLock(
        [&](RDMAConnectRetryMap &retries) {
          if (mode == ConnectMode::Foreground) {
            auto it = retries.find(endpoint);
            bool unchanged = it == retries.end() ? history->failedHandshakes.empty()
                                                 : it->second.history.failedHandshakes == history->failedHandshakes;
            if (unchanged) {
              return;
            }
            if (it != retries.end() && history->failedHandshakes.empty() && !it->second.backgroundFailureAt) {
              retries.erase(it);
              return;
            }
          }
          auto &retry = retries[endpoint];
          retry.historyAt = now;
          if (mode == ConnectMode::Background) {
            retry.backgroundFailureAt = now;
            retry.history = *history;
          } else {
            // A foreground waiter can run out of time on an otherwise viable NIC.
            // Carry only exact pairs forward, without cooling down the endpoint.
            retry.history.timedOutNics.clear();
            retry.history.failedHandshakes = history->failedHandshakes;
          }
          if (retries.size() > 256) {
            auto maxAge = std::max(kRDMAConnectHistoryMaxAge, config_.failover_cooldown());
            for (auto it = retries.begin(); it != retries.end();) {
              it = now - it->second.historyAt > maxAge ? retries.erase(it) : std::next(it);
            }
          }
        },
        endpoint);
  }
  co_return makeError(std::move(lastError));
}

void ConnectionManager::wakeWaitersSuccess(const AddressList &addr, TransportPtr transport, bool roundFinished) {
  stateShards_.withLock(
      [&](ConnStateMap &map) {
        auto it = map.find(addr);
        if (it == map.end()) return;
        auto &state = it->second;
        for (auto &waiter : state.waiters) {
          bool expected = false;
          if (waiter->fulfilled.compare_exchange_strong(expected, true)) {
            waiter->transport = transport;
            waiter->baton.post();
          }
        }
        state.waiters.clear();
        if (roundFinished) {
          state.state = ConnState::kIdle;
        }
      },
      addr);
}

void ConnectionManager::wakeFailFastWaiters(const AddressList &addr, const Status &error) {
  stateShards_.withLock(
      [&](ConnStateMap &map) {
        auto it = map.find(addr);
        if (it == map.end()) {
          return;
        }
        auto &waiters = it->second.waiters;
        folly::small_vector<WaiterEntryPtr, 4> failFastWaiters;
        for (auto &waiter : waiters) {
          if (waiter->failFast) {
            failFastWaiters.push_back(waiter);
          }
        }
        for (auto &waiter : failFastWaiters) {
          waiters.erase(waiter);
          bool expected = false;
          if (waiter->fulfilled.compare_exchange_strong(expected, true)) {
            waiter->error = error;
            waiter->baton.post();
          }
        }
      },
      addr);
}

void ConnectionManager::removeWaiter(const AddressList &addr, const WaiterEntryPtr &waiter) {
  stateShards_.withLock(
      [&](ConnStateMap &map) {
        auto it = map.find(addr);
        if (it != map.end()) {
          it->second.waiters.erase(waiter);
        }
      },
      addr);
}

void ConnectionManager::wakeWaitersError(const AddressList &addr, Status error) {
  stateShards_.withLock(
      [&](ConnStateMap &map) {
        auto it = map.find(addr);
        if (it == map.end()) return;
        auto &state = it->second;
        for (auto &waiter : state.waiters) {
          bool expected = false;
          if (waiter->fulfilled.compare_exchange_strong(expected, true)) {
            waiter->error = error;
            waiter->baton.post();
          }
        }
        state.waiters.clear();
        state.state = ConnState::kIdle;
        map.erase(it);
      },
      addr);
}

}  // namespace hf3fs::net
