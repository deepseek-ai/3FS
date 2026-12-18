#include "meta_cache_directory/server/ShardLifecycle.h"

#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Timeout.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"
#include "common/utils/EnumFormat.h"

namespace hf3fs::meta_cache_directory::server {
namespace {

monitor::CountRecorder recoverFailed("meta_cache_directory.server.recover_failed");
monitor::ValueRecorder shardPhase("meta_cache_directory.server.shard_phase",
                                  std::nullopt,
                                  /*resetWhenCollect=*/false,
                                  /*reportZero=*/true);

void reportPhase(uint32_t shard, ShardLifecycle::Phase phase, int64_t value) {
  shardPhase.set(value,
                 monitor::TagSet{{monitor::TagKey::kInstance, std::to_string(shard)},
                                 {monitor::TagKey::kTag, String(magic_enum::enum_name(phase))}});
}

void reportRetirement(const ShardLifecycle::RetirementEvent &event) {
  XLOGF(DFATAL,
        "Cache directory externally retired: shard={} instance={} phase={} observed_mode={} observed_instance={}",
        event.descriptor.shard,
        event.descriptor.instanceId,
        event.phase,
        event.observed ? magic_enum::enum_name(event.observed->mode) : std::string_view("Missing"),
        event.observed ? event.observed->descriptor.instanceId : Uuid::zero());
}

}  // namespace

ShardLifecycle::ShardLifecycle(std::shared_ptr<DirectoryShard> table,
                               uint32_t shard,
                               ControlStore &control,
                               FdbHealth &health,
                               const MetaCacheDirectoryConfig &config,
                               RetirementReporter reporter)
    : table_(std::move(table)),
      shard_(shard),
      control_(control),
      health_(health),
      config_(config),
      reporter_(reporter ? std::move(reporter) : reportRetirement),
      startup_(table_->descriptor(shard)),
      configGuard_(config_.addCallbackGuard([this] { wake_.signal(); })) {
  reportPhase(shard_, Phase::Standby, 1);
}

void ShardLifecycle::setPhase(Phase phase) {
  const auto previous = phase_.exchange(phase, std::memory_order_relaxed);
  if (previous == phase) return;
  XLOGF(INFO, "Cache shard {} instance {}: {} -> {}", shard_, startup_.descriptor.instanceId, previous, phase);
  reportPhase(shard_, previous, 0);
  reportPhase(shard_, phase, 1);
}

void ShardLifecycle::reportExternalRetirement(const std::optional<Control> &current) {
  const auto previous = phase();
  if ((previous != Phase::WriteOnly && previous != Phase::Active) || stopping_.load(std::memory_order_relaxed)) return;
  reporter_(RetirementEvent{startup_.descriptor, previous, current});
}

void ShardLifecycle::beginRetirement(const std::optional<Control> &current) {
  if (retirement_) return;
  reportExternalRetirement(current);
  // One timestamp per retirement, never renewed by failed reads or retries.
  retiredAt_ = BootClock::now();
  retirement_.emplace(startup_.descriptor);
  startup_.retired = true;
  activation_.reset();
  takeover_.reset();
  // Retirement is a new intent; a failed installation must not delay it.
  transitionFailedAt_.reset();
  initialTakeover_ = false;
  setPhase(Phase::Drain);
}

CoTryTask<void> ShardLifecycle::finishRetirement() {
  if (!transitionDue()) co_return Void{};
  auto retired = co_await control_.tryRetire(*retirement_);
  transitionFinished(bool(retired));
  CO_RETURN_ON_ERROR(retired);
  if (*retired) {
    retirement_.reset();
    setPhase(stopping_.load(std::memory_order_relaxed) ? Phase::Stopped : Phase::Standby);
  }
  co_return Void{};
}

CoTryTask<void> ShardLifecycle::install() {
  if (!transitionDue()) co_return Void{};
  auto result = co_await control_.tryInstall(startup_);
  transitionFinished(bool(result));
  if (!result) {
    if (startup_.retired) beginRetirement(std::nullopt);
    co_return makeError(result.error());
  }
  if (!*result) {
    initialTakeover_ = false;
    activation_.emplace(startup_.descriptor);
    setPhase(Phase::WriteOnly);
    co_return Void{};
  }
  if (!initialTakeover_) {
    beginRetirement(*result);
    co_return Void{};
  }
  if (stopping_.load(std::memory_order_relaxed)) co_return Void{};
  const auto old = (*result)->descriptor;
  auto drained = co_await control_.drain(old);
  transitionFinished(bool(drained));
  CO_RETURN_ON_ERROR(drained);
  if (drained->mode == Control::Mode::Drain) {
    // tryInstall only returns the immutable baseline instance for this candidate.
    if (!takeover_) takeover_.emplace(old);
    if (!stopping_.load(std::memory_order_relaxed)) {
      auto retired = co_await control_.tryDeactivate(*takeover_);
      transitionFinished(bool(retired));
      CO_RETURN_ON_ERROR(retired);
    }
  }
  co_return Void{};
}

bool ShardLifecycle::transitionDue() const {
  return !transitionFailedAt_ ||
         BootClock::now() - *transitionFailedAt_ >= std::chrono::nanoseconds(config_.control_retry_interval());
}

void ShardLifecycle::transitionFinished(bool success) {
  if (success)
    transitionFailedAt_.reset();
  else
    transitionFailedAt_ = BootClock::now();
}

CoTryTask<void> ShardLifecycle::reconcileOnce() {
  if (reconciling_.test_and_set())
    co_return makeError(RPCCode::kRequestRefused, "shard lifecycle round already running");
  SCOPE_EXIT { reconciling_.clear(); };
  if (phase() == Phase::Stopped) co_return Void{};
  // Standby is entered only before any install or after confirmed retirement.
  // All other live phases retain a possibly published candidate to fence.
  const bool attempted = phase() != Phase::Standby;
  table_->setLimits(config_.max_registrations(), config_.max_clients());

  if (stopping_.load(std::memory_order_relaxed)) {
    if (!attempted) {
      setPhase(Phase::Stopped);
      co_return Void{};
    }
    beginRetirement(std::nullopt);
    co_return co_await finishRetirement();
  }

  auto current = co_await control_.read(shard_);
  CO_RETURN_ON_ERROR(current);
  health_.recordSuccess(config_.control_check_interval());
  if (stopping_.load(std::memory_order_relaxed)) co_return Void{};
  if (retirement_) co_return co_await finishRetirement();

  const bool ours = *current && (*current)->descriptor == startup_.descriptor;
  if (attempted && ours) {
    if ((*current)->mode == Control::Mode::Active) {
      // A fresh observation also confirms an activation with an unknown reply.
      transitionFailedAt_.reset();
      initialTakeover_ = false;
      setPhase(Phase::Active);
      co_return Void{};
    }
    if ((*current)->mode == Control::Mode::WriteOnly) {
      if (phase() == Phase::Installing) transitionFailedAt_.reset();
      initialTakeover_ = false;
      setPhase(Phase::WriteOnly);
      if (!activation_) activation_.emplace(startup_.descriptor);
      if (!transitionDue()) co_return Void{};
      auto active = co_await control_.tryActivate(*activation_);
      transitionFinished(bool(active));
      CO_RETURN_ON_ERROR(active);
      if (*active) setPhase(Phase::Active);
      co_return Void{};
    }
    beginRetirement(*current);
    co_return co_await finishRetirement();
  }

  if (attempted) {
    if (phase() == Phase::Installing) co_return co_await install();
    beginRetirement(*current);
    co_return co_await finishRetirement();
  }

  // Background recovery never evicts a serving replacement. If that process
  // later retires, compete for the vacant slot using a fresh, fixed baseline.
  if (!initialTakeover_ && *current && (*current)->mode != Control::Mode::Bypass) co_return Void{};
  if (retiredAt_ && BootClock::now() - *retiredAt_ < std::chrono::nanoseconds(config_.reactivation_delay()))
    co_return Void{};

  if (startup_.retired) {
    startup_ = ControlStore::Startup(table_->rearm(shard_));
  }
  // Unknown installs keep this identity and baseline until fenced retirement.
  startup_.baseInstance = *current ? (*current)->descriptor.instanceId : Uuid::zero();
  setPhase(Phase::Installing);
  co_return co_await install();
}

void ShardLifecycle::stopping() {
  stopping_.store(true, std::memory_order_relaxed);
  wake_.signal();
}

CoTask<void> ShardLifecycle::run() {
  while (phase() != Phase::Stopped) {
    // Consume notifications before observing configuration. Subsequent updates
    // retain a token that wakes the next wait, including updates during FDB I/O.
    while (wake_.try_wait()) {
    }
    const auto started = BootClock::now();
    auto result = co_await reconcileOnce();
    if (!result) XLOGF(WARN, "Cache shard {} lifecycle will retry: {}", shard_, result.error());
    if (phase() == Phase::Stopped) break;
    const auto now = BootClock::now();
    auto next = started + std::chrono::nanoseconds(config_.control_check_interval());
    const auto retryInterval = std::chrono::nanoseconds(config_.control_retry_interval());
    if (transitionFailedAt_ && *transitionFailedAt_ + retryInterval > now)
      next = std::min(next, *transitionFailedAt_ + retryInterval);
    if (!result || stopping_.load(std::memory_order_relaxed)) next = std::min(next, now + retryInterval);
    const auto remaining = next - now;
    if (remaining > std::chrono::nanoseconds::zero()) {
      // Join the timed wait before destroying this shard or consuming another
      // notification; the semaphore wait supports timeout cancellation.
      (void)co_await folly::coro::co_awaitTry(
          folly::coro::timeoutNoDiscard(wake_.co_wait(), std::chrono::ceil<std::chrono::microseconds>(remaining)));
    }
  }
}

bool ShardLifecycle::startBackground(BackgroundRunner &runner) {
  if (stopping_.load(std::memory_order_relaxed) || started_.exchange(true)) return false;
  // stopping() drives retirement; cancellation must not abandon an unknown
  // install/activation while RPC and RDMA resources are being destroyed.
  return runner.startOnce(fmt::format("MetaCacheDirectoryLifecycle-{}", shard_),
                          [this] { return folly::coro::co_withCancellation(folly::CancellationToken{}, run()); }) &&
         runner.start(
             fmt::format("MetaCacheDirectoryRecovery-{}", shard_),
             [this] { return folly::coro::co_withCancellation(folly::CancellationToken{}, recover()); },
             config_.scan_interval_getter());
}

CoTask<void> ShardLifecycle::recover() {
  if (stopping_.load(std::memory_order_relaxed)) co_return;
  // Keep reclaiming old registrations during standby: a retired shard must not
  // leave its active table siblings permanently locked.
  auto result = co_await table_->recover(control_,
                                         shard_,
                                         config_.scan_stale_for(),
                                         config_.closed_retention(),
                                         config_.scan_batch(),
                                         config_.scan_concurrency(),
                                         5_min,
                                         &stopping_,
                                         config_.client_cleanup_batch());
  if (stopping_.load(std::memory_order_relaxed)) co_return;
  if (!result) {
    recoverFailed.addSample(1);
    XLOGF(ERR, "Meta Cache Directory recovery for shard {} failed: {}", shard_, result.error());
  }
}

}  // namespace hf3fs::meta_cache_directory::server
