#include "ControlView.h"

#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>

#include "common/kv/WithTransaction.h"
#include "common/monitor/Recorder.h"
#include "common/utils/MagicEnum.hpp"
#include "fdb/FDBRetryStrategy.h"

namespace hf3fs::meta_cache_directory::client {
namespace {
monitor::CountRecorder refreshSucceeded("meta_cache_directory.client.control_refresh_succeeded");
monitor::CountRecorder refreshRetried("meta_cache_directory.client.control_refresh_retried");
monitor::CountRecorder refreshVersionFailed("meta_cache_directory.client.control_refresh_failed",
                                            monitor::TagSet{{monitor::TagKey::kTag, "read_version"}});
monitor::CountRecorder refreshControlsFailed("meta_cache_directory.client.control_refresh_failed",
                                             monitor::TagSet{{monitor::TagKey::kTag, "read_controls"}});
monitor::LatencyRecorder refreshLatency("meta_cache_directory.client.control_refresh_latency");
}  // namespace

ControlView::~ControlView() { folly::coro::blockingWait(stop()); }

CoTryTask<void> ControlView::refresh() {
  const auto started = BootClock::now();
  SCOPE_EXIT { refreshLatency.addSample(BootClock::now() - started); };
  // All shards share one fresh snapshot and one range scan. Never reuse a
  // business transaction. The refresh only reads, so retryable errors (e.g.
  // cluster_version_changed while the FDB client connects at startup) are
  // retried; every retry resets the transaction and takes a new read version.
  // Permits are still timed from `started`, so retries only shorten them.
  // Other failures abort the whole refresh; old permits age out.
  // Maybe-committed retries must be allowed: on a real FDB transaction the
  // strategy classifies the native error code, and FDB counts
  // cluster_version_changed as maybe committed. With nothing to commit, retrying
  // it is always safe.
  bool versionFailed = false;
  size_t attempts = 0;
  auto txn = store_.newTransaction();
  auto read =
      co_await kv::WithTransaction(kv::FDBRetryStrategy({retry_.maxBackoff, retry_.maxRetries, true}))
          .run(
              static_cast<kv::IReadOnlyTransaction &>(*txn),
              [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<std::pair<int64_t, std::vector<std::optional<Control>>>> {
                if (attempts++) refreshRetried.addSample(1);
                auto version = co_await txn.getReadVersion();
                versionFailed = !version;
                CO_RETURN_ON_ERROR(version);
                auto controls = co_await store_.readAll(txn);
                CO_RETURN_ON_ERROR(controls);
                co_return std::pair{*version, std::move(*controls)};
              });
  if (!read) {
    (versionFailed ? refreshVersionFailed : refreshControlsFailed).addSample(1);
    co_return makeError(std::move(read.error()));
  }
  auto &[version, controls] = *read;
  auto next = std::make_shared<Snapshot>();
  const bool bypassRequired = bypassRequired_ && bypassRequired_();
  next->version = int64_t(requireCacheVersion(version));
  next->started = started;
  const auto deadline = started + std::chrono::nanoseconds(store_.permitTTL());
  for (uint32_t shard = 0; shard < controls.size(); ++shard) {
    auto &control = controls[shard];
    XLOGF_IF(FATAL,
             bypassRequired && control && control->mode != Control::Mode::Bypass,
             "unsafe_skip_bypass_write_fences is enabled but cache shard {} is {}",
             shard,
             magic_enum::enum_name(control->mode));
    auto &observation = next->observations[shard];
    observation.started = started;
    observation.valid = true;
    if (control) observation.control = std::make_shared<const Control>(std::move(*control));
    next->permits[shard] = Permit{deadline, observation.control};
  }
  {
    std::lock_guard lock(publishMutex_);
    auto current = snapshot_.load();
    // Equal snapshot versions renew by request start, never by response arrival.
    if (next->version > current->version || (next->version == current->version && next->started > current->started)) {
      snapshot_.store(std::move(next));
      generation_.fetch_add(1, std::memory_order_release);
    }
  }
  refreshSucceeded.addSample(1);
  co_return Void{};
}

bool ControlView::start(CPUExecutorGroup &executor) {
  if (runner_ || store_.permitTTL() <= 0_ns) return false;
  runner_ = std::make_unique<BackgroundRunner>(executor);
  return runner_->start(
      "CacheControlView",
      [this]() -> CoTask<void> {
        auto result = co_await refresh();
        if (!result) XLOGF(WARN, "Cache control record refresh failed: {}", result.error());
      },
      [this] { return Duration(std::chrono::nanoseconds(store_.permitTTL().count() / 3)); });
}

CoTask<void> ControlView::stop() {
  if (runner_) {
    co_await runner_->stopAll();
    runner_.reset();
  }
}
}  // namespace hf3fs::meta_cache_directory::client
