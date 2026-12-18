#pragma once

#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/ThreadLocal.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <optional>

#include "common/net/Network.h"
#include "common/net/Transport.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/RobinHood.h"
#include "common/utils/Shards.h"
#include "common/utils/Status.h"

namespace hf3fs::net {

class IOWorker;

// A set of transports to the same endpoint for load balancing.
// Only holds *connected* (ready) transports.
class TransportSet {
 public:
  static constexpr uint32_t kDefaultMaxConnections = 1;

  // Return a transport at the given index (or nullptr if slot is empty).
  TransportPtr acquire(uint32_t idx);

  // Add a transport to this set at the given index.
  // If the slot is already occupied by a different transport, the old one is
  // removed from the set and returned so that the caller can dispose of it
  // (otherwise it would be leaked: kept alive in the set but unreachable).
  TransportPtr add(TransportPtr tr, uint32_t idx);

  // Find the first slot in [0, maxConnections) that is empty or holds an
  // invalidated transport. Returns std::nullopt if all slots hold valid transports.
  std::optional<uint32_t> findAvailableSlot(uint32_t maxConnections);

  // Remove a transport from this set.
  bool remove(TransportPtr tr);

  // Get all transports.
  auto &transports() { return transports_; }

  // Check all transports, remove expired/failed ones.
  uint32_t checkAll(Duration expiredTime);

  // Drop all transports.
  uint32_t dropAll();

 protected:
  using TransportMap = std::map<TransportPtr, uint32_t>;

  void ensureSize(uint32_t idx);

  TransportMap::iterator erase(TransportMap::iterator it);

 private:
  TransportMap transports_{};
  std::vector<TransportMap::iterator> idxToTransport_{kDefaultMaxConnections, transports_.end()};
};

struct TransportCacheKey {
  AddressList addr;
  uint32_t idx;
  bool operator==(const TransportCacheKey &o) const { return addr == o.addr && idx == o.idx; }
};

}  // namespace hf3fs::net

template <>
struct std::hash<hf3fs::net::TransportCacheKey> {
  auto operator()(const hf3fs::net::TransportCacheKey &key) const {
    return std::hash<hf3fs::net::AddressList>{}(key.addr) ^ key.idx;
  }
};

namespace hf3fs::net {

// ConnectionManager unifies connection pooling and connection establishment.
// It replaces the old TransportPool + IOWorker getTransport/startConnect flow.
//
// Responsibilities:
//   1. Maintain pools of *ready* (connected) transports keyed by endpoint address group.
//   2. Maintain incoming (server-accepted) transports.
//   3. Provide getOrConnect() for the fire-and-forget sendAsync path (backwards compat).
//   4. Provide acquire() coroutine that guarantees a connected transport.
//   5. Exponential backoff retry on connect failure.
//   6. drop/check connections.
//
// Key invariant: only fully connected transports are stored in the outcome pool.
// During connection establishment, transports live only in the connect coroutine's
// local scope until they are ready, then they are inserted into the pool.
class ConnectionManager {
 public:
  struct Config : public ConfigBase<Config> {
    // Max connections per RDMA address group (per address for TCP) for load balancing.
    CONFIG_HOT_UPDATED_ITEM(max_connections, TransportSet::kDefaultMaxConnections);
    // After the first connection to an RDMA address group is established, proactively fill
    // the remaining slots (up to max_connections) in the background. Combined with the
    // slot -> remote-NIC striping this keeps a standby connection per remote NIC, so a
    // NIC failure fails over to an already-established connection instead of paying a
    // reconnect. No effect when max_connections == 1.
    CONFIG_HOT_UPDATED_ITEM(prefill_connections, true);
    // Maximum connect timeout per attempt (caps exponential backoff).
    CONFIG_HOT_UPDATED_ITEM(connect_retry_max_wait, 30_s);
    // Maximum total time to keep retrying connection establishment for one batch of waiters.
    CONFIG_HOT_UPDATED_ITEM(connect_retry_max_time, 60_s);

    // ===== Multi-address failover =====
    // An address is "suppressed" for this duration after a failure (connect failure or an
    // RPC-timeout-triggered connection close). Suppression only deprioritizes the address
    // when acquiring a connection for a multi-address endpoint; it never excludes the
    // address entirely, and it has no effect on single-address endpoints.
    CONFIG_HOT_UPDATED_ITEM(failover_cooldown, 5_s);
    // Per-address wait slice when acquiring a connection for a multi-address endpoint:
    // if an address cannot produce a ready connection within its slice, move on to the
    // next address. RDMA groups apply this cap only to the first waiter-driven
    // round; later retries use growing per-address budgets, and background work
    // uses the full single-address timeout within its retry budget.
    CONFIG_HOT_UPDATED_ITEM(failover_slice, 1_s);
  };

  ConnectionManager(const Config &config, bool logDebugInfo = false)
      : config_(config),
        logDebugInfo_(logDebugInfo) {}

  ~ConnectionManager();

  // Signal to stop, wake all waiters, and wait for all in-flight async
  // tasks (connectLoop, timeoutTask) to complete.
  void stopAndJoin();

  // ===== Pool management (for both incoming and connected outgoing transports) =====

  // Add an incoming (server-accepted) transport. [thread-safe]
  void addIncome(TransportPtr tr);

  // Publish a connected outgoing transport at the given slot. [thread-safe]
  // If another connect already published a valid transport there, that transport
  // wins and is returned; otherwise `tr` is inserted and returned. Any redundant
  // or displaced transport is invalidated administratively. Returns nullptr and
  // closes `tr` if hot shrink removed the target slot.
  TransportPtr addOutcome(TransportPtr tr, uint32_t idx);

  // Remove a transport from the pool. [thread-safe]
  void remove(TransportPtr tr);

  // Drop all connections.
  void dropConnections(bool dropAll = true, bool dropIncome = false);

  // Drop all connections in any group containing this address.
  void dropConnections(Address addr);

  // Drop outgoing connections in this exact group with a single pool lookup.
  void dropConnections(const AddressList &endpoint);

  // Check and remove expired/failed connections in any group containing this address.
  void checkConnections(Address addr, Duration expiredTime);

  // Check only this exact outgoing group with a single pool lookup.
  void checkConnections(const AddressList &endpoint, Duration expiredTime);

  struct OutcomeTransportRef {
    Address addr;
    std::weak_ptr<Transport> transport;
  };

  // Snapshot every valid outgoing transport, including standby slots. [thread-safe]
  // Weak references let idle/drop cleanup release transports before they are used.
  std::vector<OutcomeTransportRef> snapshotOutcomeTransports();

  // Lock a snapshot reference only if that exact transport remains valid and pooled.
  // Never acquires a replacement or starts a new connection. [thread-safe]
  TransportPtr acquireOutcomeTransport(const OutcomeTransportRef &ref);

  // ===== Address health (multi-address failover) =====

  // Record a failure on this address (connect failure / RPC-timeout close). [thread-safe]
  void markAddressFailure(Address addr);

  // Reset the failure state of this address after a successful connect. [thread-safe]
  void markAddressSuccess(Address addr);

  // An address is suppressed if it failed recently (within failover_cooldown).
  // RDMA negotiation also respects failures of the corresponding TCP address.
  // Suppressed addresses are deprioritized by the multi-address acquire. [thread-safe]
  bool addressSuppressed(Address addr);

  // ===== Connection acquisition =====

  // Get an existing ready transport for sendAsync path. [thread-safe]
  // Returns a connected transport if one exists, or nullptr.
  // If no ready transport exists, starts a background connect and returns nullptr.
  // The sendAsync path handles nullptr by queuing messages for retry.
  // Optional cache reads can respect failed-address cooldown without waiting.
  TransportPtr getReady(AddressList addr, IOWorker &ioWorker, bool respectCooldown = false);

  // Acquire a ready (connected) transport. [coroutine, thread-safe]
  // Waits until a connection is established or the timeout expires.
  // On timeout, returns kConnectTimeout error without killing the in-progress connection.
  // TCP retries timeouts and kConnectRetryable. RDMA retries all errors except
  // exhausted TCP negotiation retries, uninitialized devices,
  // or invalid parameters/configuration.
  // Three kConnectRetryable failures end a TCP connect loop with kConnectFailed
  // and the last error's message. Timeouts do not count; a new loop resets the count.
  // Non-retryable failures wake all waiters with the original status.
  // If failFast is set, the waiter is woken with an error as soon as a connect attempt
  // fails instead of waiting for the retry loop (used by the multi-address acquire to
  // move on to the next address immediately).
  CoTryTask<TransportPtr> acquire(Address addr, IOWorker &ioWorker, Duration timeout, bool failFast = false);

  // Acquire a ready (connected) transport for a multi-address endpoint. [coroutine, thread-safe]
  // All addresses must point to the same server. All-RDMA lists share a canonical
  // sorted address-list pool and connect loop, independent of insertion order.
  // Different groups (including overlapping groups) remain independent; callers
  // must consistently supply the complete group for each server.
  // TCP lists retain per-address pooling. Connection selection order:
  //   1. A ready pooled connection to a non-suppressed address (in canonical order).
  //   2. Round-robin over all addresses (non-suppressed first) with a bounded time
  //      slice per address, until a connection is ready or the timeout expires.
  // Addresses with non-retryable connect failures are not retried within this acquire;
  // if no retryable addresses remain, return the last error immediately.
  // Three TCP kConnectRetryable failures across all addresses end this acquire
  // with kConnectFailed and the last error's message.
  CoTryTask<TransportPtr> acquire(AddressList addrs, IOWorker &ioWorker, Duration timeout);

 private:
  friend class IOWorker;

  // Per-endpoint connection state for the acquire path.
  enum class ConnState : uint8_t {
    kIdle,        // No active connect attempt.
    kConnecting,  // A connect attempt is in progress.
  };

  struct WaiterEntry {
    folly::coro::Baton baton;
    std::atomic<bool> fulfilled{false};
    TransportPtr transport;
    RelativeTime deadline = RelativeTime::zero();
    std::optional<Status> error;
    // Wake with an error as soon as a single connect attempt fails (multi-address acquire).
    bool failFast{false};
  };
  using WaiterEntryPtr = std::shared_ptr<WaiterEntry>;

  struct AddrState {
    ConnState state = ConnState::kIdle;
    robin_hood::unordered_set<WaiterEntryPtr> waiters;
  };

  using ConnStateMap = robin_hood::unordered_map<AddressList, AddrState>;

  CoTryTask<TransportPtr> acquireEndpoint(AddressList addr,
                                          IOWorker &ioWorker,
                                          Duration timeout,
                                          bool failFast = false);

  // Try to get a ready transport from the outcome pool (non-blocking).
  // The single-argument overload scans all slots starting at a random one and
  // returns the first valid transport (regardless of path health).
  TransportPtr tryGetReadyFromPool(const AddressList &addr);
  TransportPtr tryGetReadyFromPool(const AddressList &addr, uint32_t idx);

  // Like tryGetReadyFromPool(addr), but skips transports whose RDMA path (remote NIC)
  // is currently suppressed. Returns nullptr if no healthy transport is pooled.
  TransportPtr tryGetReadyHealthy(const AddressList &addr, IOWorker &ioWorker);

  // Whether the address has a slot that is empty or holds an invalidated transport.
  bool hasAvailableSlot(const AddressList &addr);

  // Start the background connect loop for the address if none is running.
  void startConnectIfIdle(const AddressList &addr, IOWorker &ioWorker, bool respectCooldown);

  // If a slot is free, fire a background connect to restore the configured pool width.
  // Address failure cooldown throttles repeated attempts.
  void repairPathInBackground(const AddressList &addr, IOWorker &ioWorker);

  // Pick the target slot for a new outgoing connection: prefer the first slot
  // that is empty or holds an invalidated transport; if all slots are valid,
  // fall back to a random slot (doConnect will then reuse the existing transport).
  uint32_t pickOutcomeSlot(const AddressList &addr);

  // Start the background connect loop for an address.
  CoTask<void> connectLoop(AddressList addr, IOWorker &ioWorker, bool background = false);

  // Fill the remaining empty slots of an RDMA address in the background (see the
  // prefill_connections config). Runs at the tail of connectLoop. Failed slots are
  // retried with exponential backoff within connect_retry_max_time as long as at
  // least one valid connection to the address remains. Explicit device/port absence
  // switches to query-only probing at the IBSocket query-cache interval. At most one
  // prefill runs per address; duplicates return immediately.
  struct FailedStandby {
    uint64_t remoteNic;
    Status error;
  };
  CoTask<void> prefillConnections(AddressList addr, IOWorker &ioWorker, std::optional<FailedStandby> failedStandby);

  // Try up to two distinct local ports through one negotiation address. Ready
  // transports are published as they finish while the connect loop owns the round.
  CoTryTask<TransportPtr> connectLocalPorts(const AddressList &endpoint,
                                            Address addr,
                                            IOWorker &ioWorker,
                                            Duration timeout,
                                            uint32_t slot,
                                            bool &rdmaSetupStarted,
                                            RDMAConnectHistory &history,
                                            std::optional<FailedStandby> &failedStandby);

  TransportPtr addOutcome(TransportPtr tr, std::optional<uint32_t> slot, IBSocketRuntime *runtime);

  // Try candidate negotiation addresses for slot idx within roundTimeout.
  // connectTimeout is the normal per-address allowance before client-budget clipping.
  // Prefill preserves NIC failures for backoff/probing instead of changing aliases.
  // Returns {transport, true} if newly created, {transport, false} if found in pool.
  enum class ConnectMode { Foreground, Background, Prefill };
  CoTryTask<std::pair<TransportPtr, bool>> doConnect(const AddressList &addr,
                                                     std::vector<Address> &candidates,
                                                     IOWorker &ioWorker,
                                                     Duration connectTimeout,
                                                     Duration roundTimeout,
                                                     uint32_t idx,
                                                     bool fastFailover = false,
                                                     ConnectMode mode = ConnectMode::Foreground,
                                                     RDMAConnectHistory *history = nullptr,
                                                     std::optional<FailedStandby> *failedStandby = nullptr);

  // Wake all waiters with a successful transport.
  void wakeWaitersSuccess(const AddressList &addr, TransportPtr transport, bool roundFinished = true);

  // Wake all waiters with an error.
  void wakeWaitersError(const AddressList &addr, Status error);

  // Wake (and remove) only the fail-fast waiters with an error.
  void wakeFailFastWaiters(const AddressList &addr, const Status &error);

  // Remove a waiter that completed through its own timeout task.
  void removeWaiter(const AddressList &addr, const WaiterEntryPtr &waiter);

 private:
  const Config &config_;

  // ===== Outcome (outgoing) transport pool =====
  // Only holds *connected* transports.
  static constexpr auto kPoolShards = 32u;
  using OutcomeMap = robin_hood::unordered_map<AddressList, TransportSet>;
  Shards<OutcomeMap, kPoolShards> outcomeShards_;

  // ===== Income (incoming) transport pool =====
  using IncomeMap = robin_hood::unordered_map<void *, TransportPtr>;
  Shards<IncomeMap, kPoolShards> incomeShards_;

  // Thread-local cache for fast outcome lookups.
  struct TransportCache {
    uint64_t version{0};
    robin_hood::unordered_map<TransportCacheKey, std::weak_ptr<Transport>> transports;
  };
  folly::ThreadLocal<TransportCache> tlsCache_;
  // Administrative removal can leave a valid transport alive in another caller.
  // Invalidate cached membership whenever an outgoing transport is removed.
  std::atomic<uint64_t> poolVersion_{0};

  // ===== Connection state for acquire path =====
  static constexpr size_t kStateShards = 32u;
  Shards<ConnStateMap, kStateShards> stateShards_;

  // ===== Address health state (multi-address failover) =====
  struct AddrHealth {
    uint32_t consecutiveFailures{0};
    RelativeTime lastFailure = RelativeTime::zero();
  };
  using HealthMap = robin_hood::unordered_map<Address, AddrHealth>;
  Shards<HealthMap, kStateShards> healthShards_;

  // Retain RDMA candidate progress across connect loops. Only failed background
  // rounds start the endpoint cooldown.
  struct RDMAConnectRetryState {
    RelativeTime historyAt = RelativeTime::zero();
    std::optional<RelativeTime> backgroundFailureAt;
    RDMAConnectHistory history;
  };
  static constexpr auto kRDMAConnectHistoryMaxAge = 10_min;
  using RDMAConnectRetryMap = robin_hood::unordered_map<AddressList, RDMAConnectRetryState>;
  Shards<RDMAConnectRetryMap, kStateShards> rdmaConnectRetries_;

  // Addresses with prefill or a parallel connect round in progress.
  using PrefillingSet = robin_hood::unordered_set<AddressList>;
  Shards<PrefillingSet, kStateShards> prefillingShards_;

  bool logDebugInfo_{false};

  // ===== Async task lifecycle management =====
  std::atomic<bool> stopped_{false};
  std::atomic<uint32_t> pendingTasks_{0};
};

}  // namespace hf3fs::net
