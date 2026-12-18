#pragma once

#include <algorithm>
#include <cstdint>
#include <folly/experimental/coro/Sleep.h>
#include <optional>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/TokenBucketRateLimiter.h"

namespace hf3fs {

// Per-NIC (RDMA device) bandwidth limiter built on a continuously-refilling token bucket.
//
// Each NIC owns an independent TokenBucketRateLimiter plus its cached physical line rate
// (bytes/sec). The caller passes a fraction (ratio) of the line rate as the fill rate, so a
// single config value adapts to NICs of different speeds (25/200/400Gbps). Tokens refill
// continuously, so throttled traffic converges to a smooth rate instead of a per-second
// sawtooth; `burstSeconds` controls the tolerated instantaneous burst (bucket capacity =
// rate * burstSeconds).
//
// Two enforcement policies are provided on top of the same per-NIC bucket:
//   - tryAcquire(): reject policy. Returns false when the request does not fit within the
//     burst tolerance; the caller is expected to refuse the request (e.g. kRequestRefused).
//   - acquire():    block policy. Sleeps just long enough for the bucket to admit the
//     request, then returns. Used to apply backpressure when rejecting is not an option.
//
// A ratio <= 0 means "unlimited" and both calls admit immediately. NICs are indexed
// directly by their IB device id into a flat vector. Device ids may be sparse, so init()
// sizes the vector to (max device id + 1); any id outside that range or with an unknown
// line rate is treated as fail-open (not throttled).
class NicBandwidthLimiter {
 public:
  struct DeviceRate {
    uint8_t deviceId{};
    uint64_t lineRateBytesPerSec{};  // 0 if unknown -> that NIC is not throttled.
  };

  // Register per-NIC state and cache each NIC's line rate. Safe to call once before any
  // tryAcquire()/acquire().
  void init(const std::vector<DeviceRate> &devices) {
    uint32_t numSlots = 0;
    for (const auto &d : devices) {
      numSlots = std::max<uint32_t>(numSlots, static_cast<uint32_t>(d.deviceId) + 1);
    }
    devices_ = std::vector<Nic>(numSlots);
    for (const auto &d : devices) {
      devices_[d.deviceId].lineRateBytesPerSec = d.lineRateBytesPerSec;
    }
  }

  // Reject policy: try to charge `bytes` against (ratio x line rate) with `burstSeconds` of
  // burst tolerance. Returns true if admitted (or throttling is disabled / device unknown /
  // line rate unknown), false if it would exceed the burst tolerance. `ratio` is read on
  // every call so it can be hot-updated.
  bool tryAcquire(uint8_t deviceId, uint64_t bytes, double ratio, double burstSeconds) {
    auto rate = rateFor(deviceId, bytes, ratio);
    if (!rate) {
      return true;  // fail open
    }
    return devices_[deviceId].bucket.tryConsume(bytes, *rate, burstSeconds) ==
           TokenBucketRateLimiter::Outcome::kAdmitted;
  }

  // Block policy: reserve `bytes` against (ratio x line rate) and sleep just long enough for
  // the bucket to admit it. A request larger than the bucket is admitted after a bounded
  // wait, so it can never deadlock.
  CoTask<void> acquire(uint8_t deviceId, uint64_t bytes, double ratio, double burstSeconds) {
    auto rate = rateFor(deviceId, bytes, ratio);
    if (!rate) {
      co_return;  // fail open
    }
    auto wait = devices_[deviceId].bucket.reserve(bytes, *rate, burstSeconds);
    if (wait > Duration::zero()) {
      co_await folly::coro::sleep(wait);
    }
  }

  // Bounded block policy. Returns false without charging when the required bandwidth wait
  // exceeds maxWait.
  CoTask<bool> acquireFor(uint8_t deviceId, uint64_t bytes, double ratio, double burstSeconds, Duration maxWait) {
    auto rate = rateFor(deviceId, bytes, ratio);
    if (!rate) {
      co_return true;  // fail open
    }
    auto wait = devices_[deviceId].bucket.reserveWithin(bytes, *rate, burstSeconds, maxWait);
    if (!wait) {
      co_return false;
    }
    if (*wait > Duration::zero()) {
      co_await folly::coro::sleep(*wait);
    }
    co_return true;
  }

 private:
  struct Nic {
    TokenBucketRateLimiter bucket;
    uint64_t lineRateBytesPerSec{};
  };

  // Returns the per-second fill rate for this request, or std::nullopt if throttling does
  // not apply (disabled ratio, zero bytes, out-of-range id, or unknown line rate).
  std::optional<uint64_t> rateFor(uint8_t deviceId, uint64_t bytes, double ratio) const {
    if (ratio <= 0.0 || bytes == 0 || deviceId >= devices_.size()) {
      return std::nullopt;
    }
    auto lineRate = devices_[deviceId].lineRateBytesPerSec;
    if (lineRate == 0) {
      return std::nullopt;
    }
    return static_cast<uint64_t>(static_cast<double>(lineRate) * ratio);
  }

  std::vector<Nic> devices_;
};

}  // namespace hf3fs
