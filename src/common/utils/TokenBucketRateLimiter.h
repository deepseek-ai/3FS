#pragma once

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>

#include "common/utils/Duration.h"

namespace hf3fs {

// A lock-free, continuously-refilling token-bucket rate limiter (GCRA / virtual-time form).
//
// Unlike a fixed per-second window, tokens are replenished continuously at `rate`
// bytes/sec, so admitted traffic converges to a smooth constant rate instead of a sawtooth
// that spikes at every window boundary. A `burstSeconds` parameter controls how much
// instantaneous burst is tolerated: the effective bucket capacity is `rate * burstSeconds`
// bytes. Smaller burstSeconds -> smoother output; larger -> burstier but more forgiving.
//
// Implementation: a single atomic holds the "theoretical arrival time" (TAT) in nanoseconds
// on the steady clock. Admitting `cost = bytes` advances the TAT by `cost / rate` seconds.
// A request is within budget as long as the resulting TAT does not run ahead of now by more
// than the burst tolerance. State fits in one 64-bit atomic and is updated with a CAS, so
// the limiter is lock-free and shared across the disk-/NIC-/RDMA-level limiters.
class TokenBucketRateLimiter {
 public:
  enum class Outcome {
    kAdmitted,   // cost charged within the burst tolerance
    kExhausted,  // cost would exceed the burst tolerance (nothing charged)
  };

  // Reject policy: charge `bytes` against `rate` (bytes/sec) with `burstSeconds` of burst
  // tolerance. Returns kAdmitted (and advances the bucket) if the request fits now, else
  // kExhausted without charging. rate == 0 / bytes == 0 should be handled by the caller.
  Outcome tryConsume(uint64_t bytes, uint64_t rate, double burstSeconds) {
    uint64_t now = nowNanos();
    uint64_t cost = costNanos(bytes, rate);
    uint64_t burst = burstNanos(burstSeconds, cost);
    while (true) {
      uint64_t tat = tat_.load(std::memory_order_relaxed);
      uint64_t base = std::max(tat, now);
      uint64_t newTat = base + cost;
      // Within tolerance iff the new TAT does not run ahead of now by more than burst.
      if (newTat > now + burst) {
        return Outcome::kExhausted;
      }
      if (tat_.compare_exchange_weak(tat, newTat, std::memory_order_relaxed)) {
        return Outcome::kAdmitted;
      }
    }
  }

  // Block policy: unconditionally reserve `bytes` on the bucket and return how long the
  // caller must sleep before the reservation is honored (0 if immediately admissible). The
  // reservation is always made, so after sleeping the caller may proceed without retrying.
  // A single request larger than the bucket is still admitted after a bounded wait, so it
  // can never deadlock.
  Duration reserve(uint64_t bytes, uint64_t rate, double burstSeconds) {
    uint64_t now = nowNanos();
    uint64_t cost = costNanos(bytes, rate);
    uint64_t burst = burstNanos(burstSeconds, cost);
    while (true) {
      uint64_t tat = tat_.load(std::memory_order_relaxed);
      uint64_t base = std::max(tat, now);
      uint64_t newTat = base + cost;
      if (tat_.compare_exchange_weak(tat, newTat, std::memory_order_relaxed)) {
        // Allowed at time (newTat - burst); wait until then.
        uint64_t allowAt = newTat > burst ? newTat - burst : 0;
        return allowAt > now ? Duration{std::chrono::nanoseconds(allowAt - now)} : Duration::zero();
      }
    }
  }

  // Bounded-wait policy: admit and charge iff the required wait does not exceed `maxWait`.
  // Returns the wait duration on admission (zero = immediately admissible), or std::nullopt
  // on rejection, in which case nothing is charged -- so rejected retries do not degrade
  // the bucket state. As with reserve(), burst tolerance is at least `cost`, so a single
  // request larger than the bucket is still admissible after a bounded wait.
  std::optional<Duration> reserveWithin(uint64_t units, auto rate, double burstSeconds, Duration maxWait) {
    return reserveWithin(units,
                         rate,
                         burstSeconds,
                         maxWait,
                         nowNanos(),
                         tat_.load(std::memory_order_relaxed),
                         [&](uint64_t &tat, uint64_t newTat) {
                           return tat_.compare_exchange_weak(tat, newTat, std::memory_order_relaxed);
                         });
  }

  // Also used with an aligned Linux interprocess CAS and a shared monotonic clock.
  static std::optional<Duration> reserveWithin(uint64_t units,
                                               auto rate,
                                               double burstSeconds,
                                               Duration maxWait,
                                               uint64_t now,
                                               uint64_t tat,
                                               auto compareExchange) {
    uint64_t cost = costNanos(units, rate);
    uint64_t burst = burstNanos(burstSeconds, cost);
    uint64_t maxWaitNanos = maxWait > Duration::zero() ? static_cast<uint64_t>(maxWait.count()) : 0;
    while (true) {
      uint64_t base = std::max(tat, now);
      if (cost > std::numeric_limits<uint64_t>::max() - base) {
        return std::nullopt;
      }
      uint64_t newTat = base + cost;
      // Allowed at time (newTat - burst); reject without charging if that exceeds maxWait.
      uint64_t wait = newTat - now > burst ? newTat - now - burst : 0;
      if (wait > maxWaitNanos) {
        return std::nullopt;
      }
      if (compareExchange(tat, newTat)) {
        return Duration{std::chrono::nanoseconds(wait)};
      }
    }
  }

  // Charge policy: unconditionally charge `bytes` against the bucket without ever waiting
  // or rejecting. Used for high-priority traffic that shares a budget with lower classes:
  // charging makes the lower classes see only the leftover capacity. The accumulated debt
  // (how far TAT may run ahead of now) is clamped to `maxDebtSeconds`, so once the
  // high-priority burst quiets down, lower classes recover within that bound instead of
  // paying back an unbounded backlog.
  void forceCharge(uint64_t bytes, uint64_t rate, double maxDebtSeconds) {
    if (rate == 0 || bytes == 0) {
      return;
    }
    uint64_t now = nowNanos();
    uint64_t cost = costNanos(bytes, rate);
    uint64_t maxDebt = static_cast<uint64_t>(std::max(0.0, maxDebtSeconds) * kNanosPerSec);
    while (true) {
      uint64_t tat = tat_.load(std::memory_order_relaxed);
      uint64_t newTat = std::min(std::max(tat, now) + cost, now + maxDebt);
      if (newTat <= tat) {
        return;  // already at the debt cap; nothing more to charge.
      }
      if (tat_.compare_exchange_weak(tat, newTat, std::memory_order_relaxed)) {
        return;
      }
    }
  }

  bool idleAt(RelativeTime now) const {
    return tat_.load(std::memory_order_relaxed) <= static_cast<uint64_t>(now.count());
  }

 private:
  static uint64_t nowNanos() { return static_cast<uint64_t>(RelativeTime::now().count()); }

  // Time (ns) that `bytes` occupy on the wire at `rate` bytes/sec.
  static uint64_t costNanos(uint64_t bytes, uint64_t rate) {
    const auto cost = rate == 0 ? 0 : (static_cast<__uint128_t>(bytes) * kNanosPerSec) / rate;
    return static_cast<uint64_t>(std::min<__uint128_t>(cost, std::numeric_limits<uint64_t>::max()));
  }

  // Fractional rates such as 0.5 IO/s still charge in nanoseconds. A cost beyond the
  // virtual clock's range saturates so reserveWithin rejects it before adding it to TAT.
  static uint64_t costNanos(uint64_t units, std::floating_point auto rate) {
    const long double cost = rate > 0 ? static_cast<long double>(units) * kNanosPerSec / rate : 0;
    constexpr auto max = std::numeric_limits<uint64_t>::max();
    return cost >= max ? max : static_cast<uint64_t>(cost);
  }

  // Burst tolerance (ns). At least `cost` so a single request is never rejected forever.
  static uint64_t burstNanos(double burstSeconds, uint64_t cost) {
    auto burst = static_cast<uint64_t>(std::max(0.0, burstSeconds) * kNanosPerSec);
    return std::max(burst, cost);
  }

  static constexpr uint64_t kNanosPerSec = 1'000'000'000ull;

  // Theoretical arrival time (ns, steady clock). 0 means "idle / fully replenished".
  std::atomic<uint64_t> tat_{0};
};

}  // namespace hf3fs
