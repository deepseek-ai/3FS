#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <folly/Synchronized.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/experimental/coro/Mutex.h>
#include <utility>
#include <vector>

#include "HotData.h"
#include "LeaseInfo.h"
#include "MgmtdData.h"
#include "RoutingInfoRelay.h"
#include "common/monitor/Recorder.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/CoroSynchronized.h"
#include "common/utils/DefaultRetryStrategy.h"
#include "core/app/ServerEnv.h"
#include "core/user/UserStoreEx.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fbs/mgmtd/PersistentNodeInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fdb/FDBRetryStrategy.h"
#include "mgmtd/store/MgmtdStore.h"

namespace hf3fs::mgmtd {
struct MgmtdConfig;

using ClientSessionMap = RHStringHashMap<ClientSession>;

// RecordLatency policy for CoroSynchronized lock-hold monitoring.
// Each <MetricPrefix, Method, Exclusive> combination gets its own set of static recorders,
// initialized thread-safely by the compiler (C++11 magic statics). After init, only addSample
// is called, which is already thread-safe. Zero runtime locking.
template <NameWrapper MetricPrefix>
struct MgmtdCoLockRecorder {
  template <NameWrapper Method, bool Exclusive>
  static void record(std::chrono::nanoseconds latency) {
    static auto tags = [] {
      monitor::TagSet t;
      t.addTag(monitor::TagKey::kInstance, String(std::string_view(Method)));
      t.addTag(monitor::TagKey::kTag, Exclusive ? "Exclusive" : "Shared");
      return t;
    }();
    static monitor::LatencyRecorder lr(fmt::format("MgmtdService.{}.Latency", std::string_view(MetricPrefix)), tags);
    static monitor::CountRecorder cr(fmt::format("MgmtdService.{}.Count", std::string_view(MetricPrefix)), tags);
    static monitor::CountRecorder ur(fmt::format("MgmtdService.{}.Usage", std::string_view(MetricPrefix)), tags);
    lr.addSample(Duration(latency));
    cr.addSample(1);
    ur.addSample(latency.count());
  }
};

class ShardedClientSessionMap {
 public:
  using Shard = CoroSynchronized<ClientSessionMap, MgmtdCoLockRecorder<"SessionLock">>;
  static constexpr size_t kShardCount = 64;
  static constexpr size_t kInitialShardCapacity = 256;
  static constexpr size_t kInitialTotalCapacity = kShardCount * kInitialShardCapacity;

  ShardedClientSessionMap();

  template <NameWrapper method>
  CoTask<typename Shard::MonitoredLockPtr> coLock(std::string_view clientId) {
    auto lock = co_await coLockShard<method>(shardIndex(clientId));
    co_return std::move(lock);
  }

  template <NameWrapper method>
  CoTask<typename Shard::MonitoredSharedLockPtr> coSharedLock(std::string_view clientId) {
    auto lock = co_await coSharedLockShard<method>(shardIndex(clientId));
    co_return std::move(lock);
  }

  template <NameWrapper method>
  CoTask<typename Shard::MonitoredLockPtr> coLockShard(size_t shard) {
    auto lock = co_await shards_[shard].template coLock<method>();
    co_return std::move(lock);
  }

  template <NameWrapper method>
  CoTask<typename Shard::MonitoredSharedLockPtr> coSharedLockShard(size_t shard) {
    auto lock = co_await shards_[shard].template coSharedLock<method>();
    co_return std::move(lock);
  }

  template <NameWrapper method>
  CoTask<void> clear() {
    std::vector<typename Shard::MonitoredLockPtr> locks;
    locks.reserve(kShardCount);
    for (size_t shard = 0; shard < kShardCount; ++shard) {
      auto lock = co_await coLockShard<method>(shard);
      locks.emplace_back(std::move(lock));
    }
    for (auto &lock : locks) {
      lock->clear();
    }
    co_return;
  }

 private:
  static size_t shardIndex(std::string_view clientId) { return StringHash{}(clientId) % kShardCount; }

  std::array<Shard, kShardCount> shards_;
};

struct MgmtdState {
  MgmtdState(std::shared_ptr<core::ServerEnv> env, const MgmtdConfig &config);
  ~MgmtdState();

  UtcTime utcNow();
  Result<Void> validateClusterId(const core::ServiceOperation &ctx, std::string_view clusterId);
  CoTryTask<void> validateAdmin(const core::ServiceOperation &ctx, const flat::UserInfo &userInfo);
  CoTask<std::optional<flat::MgmtdLeaseInfo>> currentLease(UtcTime now);
  flat::NodeId selfId() const;
  kv::FDBRetryStrategy createRetryStrategy();

  const std::shared_ptr<core::ServerEnv> env_;
  flat::NodeInfo selfNodeInfo_;
  flat::PersistentNodeInfo selfPersistentNodeInfo_;
  const MgmtdConfig &config_;

  MgmtdStore store_;
  core::UserStoreEx userStore_;

  class WriterMutexGuard {
   public:
    WriterMutexGuard(std::unique_lock<folly::coro::Mutex> mu, std::string_view m)
        : mu_(std::move(mu)),
          method_(m) {}
    WriterMutexGuard(WriterMutexGuard &&other) = default;
    ~WriterMutexGuard();

   private:
    std::unique_lock<folly::coro::Mutex> mu_;
    std::string_view method_;
    SteadyTime start_ = SteadyClock::now();
  };

  template <NameWrapper method>
  CoTask<WriterMutexGuard> coScopedLock() {
    auto mu = co_await writerMu_.co_scoped_lock();
    co_return WriterMutexGuard(std::move(mu), method);
  }

  // ---- RCU-based MgmtdData access ----
  //
  // Readers: call loadData() to atomically load a shared_ptr snapshot.
  //   No lock needed. The returned shared_ptr keeps the data alive.
  //
  // Writers: must hold writerMu_ (via coScopedLock). Then call
  //   rcuUpdateData(handler) which copies the current data, applies the
  //   handler to the copy, and atomically publishes the new version.
  //
  // This eliminates the CoroSynchronized reader/writer lock entirely;
  // readers never block writers and vice versa.

  /// Load a read-only snapshot of MgmtdData. Lock-free for readers.
  std::shared_ptr<const MgmtdData> loadData() const { return data_.load(); }

  /// Store a new MgmtdData snapshot. Must be called under writerMu_.
  void storeData(std::shared_ptr<const MgmtdData> newData) { data_.store(std::move(newData)); }

  /// RCU update: copy current data, apply handler, publish new version.
  /// Must be called under writerMu_.
  template <typename Handler>
  void rcuUpdateData(Handler &&handler) {
    auto oldData = loadData();
    auto newData = std::make_shared<MgmtdData>(*oldData);
    handler(*newData);
    storeData(std::move(newData));
  }

  /// Lease: lives outside MgmtdData so publishing an extension never waits on writerMu_
  /// (a delayed publish falsely demotes the primary). Single writer (the serial
  /// ExtendLease task), lock-free readers.
  std::shared_ptr<const LeaseInfo> loadLease() const { return lease_.load(); }
  void storeLease(LeaseInfo lease) { lease_.store(std::make_shared<const LeaseInfo>(std::move(lease))); }
  void resetLease() {
    auto leaseInfo = *loadLease();
    leaseInfo.lease.reset();
    storeLease(std::move(leaseInfo));
  }

  /// Hot data: updated by heartbeat, lives outside RCU. Protected by writerMu_ for writes,
  /// but reads are lock-free (all fields are atomic).
  HotData hotData_;

  /// Cache for getRoutingInfo responses.
  /// Lives outside MgmtdData to avoid deep-copy on every rcuUpdateData().
  mutable RoutingInfoCaches routingInfoCaches_;

  /// What this node answers GetRoutingInfo from while it is not the primary.
  RoutingInfoRelay routingInfoRelay_;

  ShardedClientSessionMap clientSessionMap_;

 private:
  // RCU data: readers load atomically, writers copy-modify-store under writerMu_.
  folly::atomic_shared_ptr<const MgmtdData> data_;

  // Lease slot: single writer (ExtendLease bg task), lock-free readers. See loadLease().
  folly::atomic_shared_ptr<const LeaseInfo> lease_;

  // logical lock for protecting the whole processing of a writer operation
  // during which read-modify-write will be performed on `data_`
  folly::coro::Mutex writerMu_;
};
}  // namespace hf3fs::mgmtd
