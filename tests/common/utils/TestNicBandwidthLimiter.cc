#include <atomic>
#include <chrono>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <thread>
#include <vector>

#include "common/utils/NicBandwidthLimiter.h"
#include "common/utils/Size.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

using namespace std::chrono;

constexpr uint8_t kDev0 = 0;
constexpr uint8_t kDev1 = 1;

// ---- reject policy: tryAcquire() ----

// ratio <= 0 disables throttling: every request is admitted, even huge ones.
TEST(TestNicBandwidthLimiter, UnlimitedWhenRatioZero) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 100_MB}});
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(limiter.tryAcquire(kDev0, 100_GB, /*ratio=*/0.0, /*burstSeconds=*/0.1));
  }
}

// A NIC whose line rate is unknown (0) cannot derive a rate and is not throttled.
TEST(TestNicBandwidthLimiter, UnknownLineRateFailsOpen) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 0}});
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(limiter.tryAcquire(kDev0, 1_GB, 1.0, 0.1));
  }
}

// bytes == 0 is always admitted and consumes nothing.
TEST(TestNicBandwidthLimiter, ZeroBytesAdmitted) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 100_MB}});
  ASSERT_TRUE(limiter.tryAcquire(kDev0, 0, 1.0, 0.1));
}

// A device id outside the initialized range is not throttled (fail open).
TEST(TestNicBandwidthLimiter, UnknownDeviceFailsOpen) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 100_MB}});  // only device id 0 exists.
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(limiter.tryAcquire(kDev1, 1_GB, 1.0, 0.1));
  }
}

// The bucket admits up to (rate x burst) immediately, then rejects further requests until
// it refills. With a 100MiB/s rate and 0.1s burst the bucket capacity is ~10MiB.
TEST(TestNicBandwidthLimiter, AdmitsWithinBurstRejectsOverflow) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 100_MB}});
  const double burst = 0.1;  // 100MiB/s x 0.1s == 10MiB capacity

  // First ~10 x 1MiB fit in the initial burst.
  int admitted = 0;
  for (int i = 0; i < 10; ++i) {
    if (limiter.tryAcquire(kDev0, 1_MB, 1.0, burst)) {
      ++admitted;
    }
  }
  ASSERT_GE(admitted, 9);  // ~10MiB capacity; allow tiny refill slack
  // The bucket is now drained; an immediate further request is rejected.
  ASSERT_FALSE(limiter.tryAcquire(kDev0, 1_MB, 1.0, burst));
}

// A fractional ratio scales the fill rate (and thus the burst capacity).
TEST(TestNicBandwidthLimiter, FractionalRatioScalesRate) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 100_MB}});
  // ratio 0.5 -> 50MiB/s; burst 0.1s -> ~5MiB capacity.
  const double ratio = 0.5;
  const double burst = 0.1;

  int admitted = 0;
  for (int i = 0; i < 5; ++i) {
    if (limiter.tryAcquire(kDev0, 1_MB, ratio, burst)) {
      ++admitted;
    }
  }
  ASSERT_GE(admitted, 4);
  ASSERT_FALSE(limiter.tryAcquire(kDev0, 1_MB, ratio, burst));
}

// The bucket refills continuously: after draining it, waiting lets requests through again.
TEST(TestNicBandwidthLimiter, BucketRefillsOverTime) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 10_MB}});  // 10MiB/s
  const double burst = 0.1;        // ~1MiB capacity

  ASSERT_TRUE(limiter.tryAcquire(kDev0, 1_MB, 1.0, burst));   // drains the bucket
  ASSERT_FALSE(limiter.tryAcquire(kDev0, 1_MB, 1.0, burst));  // empty

  // 1MiB at 10MiB/s refills in ~100ms; wait a bit longer.
  std::this_thread::sleep_for(milliseconds(200));
  ASSERT_TRUE(limiter.tryAcquire(kDev0, 1_MB, 1.0, burst));
}

// Each NIC has an independent bucket and line rate: saturating dev0 must not affect dev1.
TEST(TestNicBandwidthLimiter, PerNicIndependence) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 4_MB}, {kDev1, 4_MB}});
  const double burst = 0.1;

  ASSERT_TRUE(limiter.tryAcquire(kDev0, 1_MB, 1.0, burst));   // partially drain dev0
  ASSERT_FALSE(limiter.tryAcquire(kDev0, 1_MB, 1.0, burst));  // dev0 drained
  // dev1 is untouched.
  ASSERT_TRUE(limiter.tryAcquire(kDev1, 1_MB, 1.0, burst));
}

// Sparse device ids are supported: the vector is sized to (max id + 1).
TEST(TestNicBandwidthLimiter, SparseDeviceIds) {
  NicBandwidthLimiter limiter;
  constexpr uint8_t kSparse = 7;
  limiter.init({{kSparse, 4_MB}});
  const double burst = 0.1;

  ASSERT_TRUE(limiter.tryAcquire(kSparse, 1_MB, 1.0, burst));
  ASSERT_FALSE(limiter.tryAcquire(kSparse, 1_MB, 1.0, burst));
  // An unregistered id in the gap (line rate 0) fails open.
  ASSERT_TRUE(limiter.tryAcquire(/*deviceId=*/3, 1_GB, 1.0, burst));
}

// ---- block policy: acquire() ----

// ratio <= 0 / unknown line rate: acquire never blocks.
TEST(TestNicBandwidthLimiter, AcquireUnlimitedDoesNotBlock) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 100_MB}, {kDev1, 0}});

  auto start = steady_clock::now();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (int i = 0; i < 50; ++i) {
      co_await limiter.acquire(kDev0, 100_GB, /*ratio=*/0.0, 0.1);  // disabled
      co_await limiter.acquire(kDev1, 100_GB, 1.0, 0.1);            // unknown line rate
    }
  }());
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_LT(elapsed.count(), 200);
}

// acquire blocks just long enough to pace traffic at the configured rate. Pushing 12MiB at
// 4MiB/s with no burst takes ~3s.
TEST(TestNicBandwidthLimiter, AcquireBlocksToPaceRate) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 4_MB}});  // 4MiB/s at ratio 1.0

  auto start = steady_clock::now();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (int i = 0; i < 12; ++i) {
      co_await limiter.acquire(kDev0, 1_MB, 1.0, /*burstSeconds=*/0.0);
    }
  }());
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_GE(elapsed.count(), 2500);
  ASSERT_LT(elapsed.count(), 5000);
}

// A single acquire larger than the bucket is admitted after a bounded wait (never
// deadlocks).
TEST(TestNicBandwidthLimiter, AcquireOversizedDoesNotDeadlock) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 16_MB}});

  auto start = steady_clock::now();
  folly::coro::blockingWait(limiter.acquire(kDev0, 16_MB, 1.0, /*burstSeconds=*/0.0));
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_LT(elapsed.count(), 2000);
}

TEST(TestNicBandwidthLimiter, AcquireForRejectsExcessiveWait) {
  NicBandwidthLimiter limiter;
  limiter.init({{kDev0, 1_MB}});

  folly::coro::blockingWait(limiter.acquire(kDev0, 1_MB, 1.0, /*burstSeconds=*/0.0));
  auto start = steady_clock::now();
  auto admitted = folly::coro::blockingWait(limiter.acquireFor(kDev0, 1_MB, 1.0, 0.0, 10_ms));
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);

  ASSERT_FALSE(admitted);
  ASSERT_LT(elapsed.count(), 200);
}

}  // namespace
}  // namespace hf3fs::test
