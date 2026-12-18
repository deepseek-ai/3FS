#pragma once

#include <algorithm>
#include <chrono>
#include <fmt/format.h>
#include <string>

#include "common/utils/UtcTime.h"

namespace hf3fs {

class ExponentialBackoffRetry {
 public:
  ExponentialBackoffRetry(std::chrono::milliseconds initWaitTime,
                          std::chrono::milliseconds maxWaitTime,
                          std::chrono::milliseconds maxRetryTime)
      : startTime_(SteadyClock::now()),
        initWaitTime_(initWaitTime),
        maxWaitTime_(std::max(initWaitTime_, maxWaitTime)),
        maxRetryTime_(std::max(maxWaitTime_, maxRetryTime)),
        nextWaitTime_(initWaitTime) {}

  std::chrono::milliseconds getWaitTime() {
    auto elapsedTime = getElapsedTime();

    // give up if the remaining budget is less than initWaitTime_ / 2: an attempt with a tiny
    // timeout cannot plausibly complete, and its timeout error would clobber the more
    // informative error from the last completed attempt
    if (elapsedTime + initWaitTime_ / 2 >= maxRetryTime_) {
      return std::chrono::milliseconds::zero();
    }

    std::chrono::milliseconds waitTime = std::min(nextWaitTime_, maxRetryTime_ - elapsedTime);
    nextWaitTime_ = std::min(nextWaitTime_ * kWaitTimeMultiplier, maxWaitTime_);

    return waitTime;
  }

  hf3fs::SteadyTime getStartTime() const { return startTime_; }

  std::chrono::milliseconds getElapsedTime() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - startTime_);
  }

  std::string describe() const {
    return fmt::format("initWait={}ms, maxWait={}ms, maxRetry={}ms",
                       initWaitTime_.count(),
                       maxWaitTime_.count(),
                       maxRetryTime_.count());
  }

  void scaleTimeouts(uint32_t multiplier) {
    initWaitTime_ *= multiplier;
    maxWaitTime_ *= multiplier;
    maxRetryTime_ *= multiplier;
    nextWaitTime_ *= multiplier;
  }

  std::chrono::milliseconds getInitWaitTime() const { return initWaitTime_; }
  std::chrono::milliseconds getMaxWaitTime() const { return maxWaitTime_; }
  std::chrono::milliseconds getMaxRetryTime() const { return maxRetryTime_; }

 private:
  static constexpr uint32_t kWaitTimeMultiplier = 2;

  const hf3fs::SteadyTime startTime_;
  std::chrono::milliseconds initWaitTime_;
  std::chrono::milliseconds maxWaitTime_;
  std::chrono::milliseconds maxRetryTime_;
  std::chrono::milliseconds nextWaitTime_;
};
}  // namespace hf3fs
