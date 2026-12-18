#pragma once

#include <algorithm>
#include <mutex>
#include <optional>

#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::meta_cache_directory::server {

// One per directory server, updated only by shard lifecycle observations and
// read by RPC probes. This is a snapshot, not an independent health worker.
// Recovery, capacity and individual shard ownership do not affect this state.
class FdbHealth {
 public:
  // Grant one startup grace period before publishing any shard. Starting a
  // later shard must not renew it or overwrite an actual successful read.
  void start(Duration cadence = 0_ns) {
    std::lock_guard lock(mutex_);
    if (!lastSuccess_) {
      lastSuccess_ = BootClock::now();
      lastSuccessCadence_ = cadence;
    }
  }

  void recordSuccess(Duration cadence = 0_ns) {
    std::lock_guard lock(mutex_);
    lastSuccess_ = BootClock::now();
    lastSuccessCadence_ = cadence;
  }

  Result<Void> check(Duration timeout, Duration cadence) {
    std::lock_guard lock(mutex_);
    // A shorter hot-updated cadence wakes the lifecycle, but a probe may run
    // before that new observation completes. Preserve the old scheduling
    // allowance until a real success adopts the new cadence. Its deadline is
    // still anchored to lastSuccess_: configuration changes never renew it.
    return checkLocked(timeout + std::max(cadence, lastSuccessCadence_));
  }

 private:
  Result<Void> checkLocked(Duration validFor) const {
    if (lastSuccess_ && BootClock::now() - *lastSuccess_ >= std::chrono::nanoseconds(validFor))
      return makeError(RPCCode::kRequestRefused, "directory server cannot access FDB");
    return Void{};
  }

  std::mutex mutex_;
  std::optional<BootTime> lastSuccess_;
  Duration lastSuccessCadence_ = 0_ns;
};

}  // namespace hf3fs::meta_cache_directory::server
