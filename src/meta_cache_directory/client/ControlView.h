#pragma once

#include <array>
#include <atomic>
#include <folly/ThreadLocal.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <functional>
#include <memory>
#include <mutex>

#include "common/utils/BackgroundRunner.h"
#include "common/utils/Duration.h"
#include "meta_cache_directory/common/ControlStore.h"

namespace hf3fs::meta_cache_directory::client {

// A time-limited local copy of one shard's control record. The mode decides the
// path: BYPASS commits directly, every other mode registers with the recorded
// instance; only ACTIVE authorizes cache reads.
struct Permit {
  BootTime deadline{};
  std::shared_ptr<const Control> control;  // empty: record absent, implicit BYPASS
  bool valid() const { return BootClock::now() < deadline; }
  bool bypass() const { return !control || control->mode == Control::Mode::Bypass; }
  const ShardDescriptor *writeTarget() const { return bypass() ? nullptr : &control->descriptor; }
  bool canCacheRead() const { return control && control->mode == Control::Mode::Active; }
};

// Retry bounds of one ControlView::refresh(). Maybe-committed errors are always
// retried: the refresh only reads, and FDB classifies cluster_version_changed as
// maybe committed. Backoff waits add up to about 2.6s with the defaults; the
// time of each attempt's reads comes on top of that.
struct ControlRefreshRetry {
  Duration maxBackoff = 500_ms;
  size_t maxRetries = 10;
};

// The client side's single entry point to the control plane: one fresh kv
// snapshot covering every shard, refreshed as a unit. It serves three views:
//   - permit(shard): the write authorization (BYPASS commits directly, every
//     other mode registers with the recorded instance);
//   - readPermit(shard): the permit a cache read may use, present only while
//     the snapshot is fresh and the record is ACTIVE;
//   - observe(shard): the latest observation, including expired ones, for the
//     failure detector.
// Descriptors are published in the control record together with the mode, so
// there is no separate descriptor RPC or client-side registry.
//
// Only fresh control reads create permits. Copies held by attempts keep their
// original deadline even after a later observation replaces the cache. The
// latest observation (even expired) stays readable for controllers.
// Store and executor must outlive this object; stop before destroying either.
class ControlView {
 public:
  struct Observation {
    BootTime started{};  // local time the refresh was issued (BootClock::now)
    std::shared_ptr<const Control> control;
    bool valid = false;  // false: never observed
  };

  // A reader pins one immutable generation across all shard lookups and awaits.
  struct Snapshot {
    std::optional<Permit> permit(uint32_t shard) const {
      if (shard >= permits.size() || !permits[shard] || !permits[shard]->valid()) return std::nullopt;
      return permits[shard];
    }
    std::optional<Permit> readPermit(uint32_t shard) const {
      const auto *result = readPermitRef(shard);
      return result ? std::optional<Permit>(*result) : std::nullopt;
    }
    // readPermit() without copying the permit (and its shared control record):
    // the pointer is valid while this snapshot is held. Holding the snapshot
    // does not extend the permit's own deadline.
    const Permit *readPermitRef(uint32_t shard) const {
      if (shard >= permits.size() || !permits[shard]) return nullptr;
      const auto &permit = *permits[shard];
      return permit.valid() && permit.canCacheRead() ? &permit : nullptr;
    }

   private:
    friend class ControlView;
    int64_t version = -1;
    BootTime started{};
    std::array<Observation, Layout::shardCount()> observations{};
    std::array<std::optional<Permit>, Layout::shardCount()> permits{};
  };
  // The latest published snapshot. Each thread keeps its own owner of it and
  // replaces that owner only after a publication, so readers share no
  // reference count: a returned pointer counts on the calling thread's owner.
  // A thread's owner keeps the last snapshot it saw alive until its next call
  // or exit; that costs memory only, since permits carry their own deadlines.
  std::shared_ptr<const Snapshot> snapshot() const {
    auto &cached = *threadSnapshot_;
    const auto generation = generation_.load(std::memory_order_acquire);
    if (cached.generation != generation) {
      cached.owner = std::make_shared<const std::shared_ptr<const Snapshot>>(snapshot_.load());
      cached.generation = generation;
    }
    return std::shared_ptr<const Snapshot>(cached.owner, cached.owner->get());
  }

  explicit ControlView(ControlStore &store, ControlRefreshRetry retry = {})
      : store_(store),
        retry_(retry) {}
  ~ControlView();
  // One fresh snapshot for every shard; never installs a partially failed refresh.
  // Retryable transaction errors are retried a bounded number of times.
  CoTryTask<void> refresh();
  std::optional<Permit> permit(uint32_t shard) const { return snapshot()->permit(shard); }
  // The permit a cache read may use for `shard` (its descriptor), or
  // nullopt when the cache must not be read now: missing/expired snapshot,
  // BYPASS, DRAIN or WRITE_ONLY. Callers wait for the next refresh or take the
  // uncached path; observe() tells those apart.
  std::optional<Permit> readPermit(uint32_t shard) const { return snapshot()->readPermit(shard); }
  Observation observe(uint32_t shard) const {
    auto current = snapshot();
    return shard < current->observations.size() ? current->observations[shard] : Observation{};
  }
  bool start(CPUExecutorGroup &executor);
  CoTask<void> stop();
  bool belongsTo(const ControlStore &store) const { return &store_ == &store; }
  // While `required()` returns true, a refresh that observes a control record
  // other than BYPASS terminates the process. See Writer::Config. Install
  // before start(); the assignment is not synchronized with the refresh thread.
  void requireBypassWhen(std::function<bool()> required) { bypassRequired_ = std::move(required); }

 private:
  ControlStore &store_;
  const ControlRefreshRetry retry_;
  std::function<bool()> bypassRequired_;
  // Serializes publishers only; readers never acquire this mutex.
  std::mutex publishMutex_;
  folly::atomic_shared_ptr<const Snapshot> snapshot_{std::make_shared<const Snapshot>()};
  // Bumped after every publication of snapshot_, invalidating the per-thread owners.
  std::atomic<uint64_t> generation_{1};
  struct ThreadSnapshot {
    uint64_t generation = 0;
    std::shared_ptr<const std::shared_ptr<const Snapshot>> owner;
  };
  mutable folly::ThreadLocal<ThreadSnapshot> threadSnapshot_;
  std::unique_ptr<BackgroundRunner> runner_;
};

}  // namespace hf3fs::meta_cache_directory::client
