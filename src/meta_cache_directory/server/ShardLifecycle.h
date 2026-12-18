#pragma once

#include <atomic>
#include <folly/fibers/Semaphore.h>
#include <functional>
#include <memory>
#include <optional>

#include "common/utils/BackgroundRunner.h"
#include "meta_cache_directory/common/ControlStore.h"
#include "meta_cache_directory/server/DirectoryShard.h"
#include "meta_cache_directory/server/FdbHealth.h"
#include "meta_cache_directory/server/MetaCacheDirectoryConfig.h"

namespace hf3fs::meta_cache_directory::server {

// One serial control loop per logical shard, including startup and shutdown:
// Standby -> Installing -> WriteOnly -> Active -> Drain -> Standby (or Stopped).
// Every round reads FDB, even during standby and safety waits. An incarnation
// keeps its identity across unknown results; retirement fences it before a new
// identity can be installed. The physical table and registrations survive.
class ShardLifecycle {
 public:
  enum class Phase { Standby, Installing, WriteOnly, Active, Drain, Stopped };

  struct RetirementEvent {
    ShardDescriptor descriptor;
    Phase phase;
    std::optional<Control> observed;
  };
  // Diagnostics are replaceable in tests so recovery is exercised in Debug as
  // well. The production default reports DFATAL; there is no configuration bypass.
  using RetirementReporter = std::function<void(const RetirementEvent &)>;

  ShardLifecycle(std::shared_ptr<DirectoryShard> table,
                 uint32_t shard,
                 ControlStore &control,
                 FdbHealth &health,
                 const MetaCacheDirectoryConfig &config,
                 RetirementReporter reporter = {});

  uint32_t shard() const { return shard_; }
  const std::shared_ptr<DirectoryShard> &table() const { return table_; }
  Phase phase() const { return phase_.load(std::memory_order_relaxed); }
  ShardDescriptor descriptor() const { return table_->descriptor(shard_); }

  // A single nonblocking lifecycle round, also exposed for deterministic tests.
  // Concurrent rounds are refused. Only this flow changes lifecycle state.
  CoTryTask<void> reconcileOnce();
  // Registration cleanup has no health/lifecycle decisions and may run independently.
  CoTask<void> recover();
  // Call after RPC listeners are ready. Startup uses the same control loop as
  // recovery, but only a retired incarnation waits before reinstalling.
  // Dependencies must survive runner.stopAll().
  bool startBackground(BackgroundRunner &runner);
  // Wake the lifecycle loop to retire its last candidate, then exit. Call before
  // runner.stopAll(): cancellation must not abandon unknown control submissions.
  void stopping();

 private:
  CoTask<void> run();
  CoTryTask<void> install();
  CoTryTask<void> finishRetirement();
  void beginRetirement(const std::optional<Control> &current);
  void setPhase(Phase phase);
  void reportExternalRetirement(const std::optional<Control> &current);
  bool transitionDue() const;
  void transitionFinished(bool success);

  std::shared_ptr<DirectoryShard> table_;
  const uint32_t shard_;
  ControlStore &control_;
  FdbHealth &health_;
  const MetaCacheDirectoryConfig &config_;
  RetirementReporter reporter_;
  ControlStore::Startup startup_;
  std::optional<ControlStore::Activation> activation_;
  std::optional<ControlStore::Retirement> retirement_;
  std::optional<ControlStore::Deactivation> takeover_;
  // Initial startup has no retirement to cool down from.
  std::optional<BootTime> retiredAt_;
  // Migration retries back off independently of the same loop's health reads.
  // Keep the failure time so hot updates apply without restarting the wait.
  std::optional<BootTime> transitionFailedAt_;
  // Preserve one startup takeover at a fixed baseline. Later incarnations only
  // acquire an empty/BYPASS slot; they never preempt another serving process.
  bool initialTakeover_ = true;
  std::atomic<bool> stopping_ = false;
  std::atomic<bool> started_ = false;
  std::atomic_flag reconciling_ = ATOMIC_FLAG_INIT;
  std::atomic<Phase> phase_{Phase::Standby};
  folly::fibers::Semaphore wake_{0};
  // Destroy the guard before the callback's referenced state.
  std::unique_ptr<config::ConfigCallbackGuard> configGuard_;
};

}  // namespace hf3fs::meta_cache_directory::server
