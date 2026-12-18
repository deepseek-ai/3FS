#include <chrono>
#include <limits>
#include <thread>

#include "common/utils/Size.h"
#include "common/utils/TokenBucketRateLimiter.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

using namespace std::chrono;
using namespace std::chrono_literals;

// ---- bounded-wait policy: reserveWithin() ----

// Requests within the burst tolerance are admitted with zero wait.
TEST(TestTokenBucketRateLimiter, ReserveWithinAdmitsImmediatelyWithinBurst) {
  TokenBucketRateLimiter bucket;
  // 10MiB/s x 1s burst -> ~10MiB capacity.
  auto wait = bucket.reserveWithin(1_MB, 10_MB, /*burstSeconds=*/1.0, /*maxWait=*/Duration::zero());
  ASSERT_TRUE(wait.has_value());
  ASSERT_EQ(*wait, Duration::zero());
}

// Overflowing the burst is admitted iff the required wait fits in maxWait, and the
// returned wait reflects the rate.
TEST(TestTokenBucketRateLimiter, ReserveWithinReturnsBoundedWait) {
  TokenBucketRateLimiter bucket;
  // Drain the bucket: 4MiB against 4MiB/s with no burst -> next request must wait ~1s.
  ASSERT_TRUE(bucket.reserveWithin(4_MB, 4_MB, /*burstSeconds=*/0.0, Duration{seconds(10)}).has_value());

  auto wait = bucket.reserveWithin(4_MB, 4_MB, 0.0, Duration{seconds(10)});
  ASSERT_TRUE(wait.has_value());
  ASSERT_GE(wait->count(), duration_cast<nanoseconds>(500ms).count());
  ASSERT_LE(wait->count(), duration_cast<nanoseconds>(3s).count());
}

// A request whose wait would exceed maxWait is rejected and must NOT charge the bucket.
// (Note: on an idle bucket a single oversized request is always admitted because burst is
// clamped up to its cost -- the no-deadlock guarantee; rejection applies once the bucket
// carries debt from earlier traffic.)
TEST(TestTokenBucketRateLimiter, ReserveWithinRejectsWithoutCharging) {
  TokenBucketRateLimiter bucket;
  // Drain the ~1MiB capacity (1MiB/s x 1s): TAT is now ~1s ahead.
  ASSERT_TRUE(bucket.reserveWithin(1_MB, 1_MB, /*burstSeconds=*/1.0, Duration::zero()).has_value());

  // Another 1MiB would need ~1s of wait -> rejected with maxWait=100ms.
  auto rejected = bucket.reserveWithin(1_MB, 1_MB, 1.0, /*maxWait=*/Duration{milliseconds(100)});
  ASSERT_FALSE(rejected.has_value());

  // Nothing was charged by the rejection: a small follow-up only pays for the *first*
  // request's debt (~0.1s wait), not for the rejected one (~1.1s).
  auto wait = bucket.reserveWithin(100_KB, 1_MB, 1.0, Duration{seconds(10)});
  ASSERT_TRUE(wait.has_value());
  ASSERT_LE(wait->count(), duration_cast<nanoseconds>(500ms).count());
}

// Burst tolerance is at least the cost of a single request, so an oversized request is
// admissible (after a bounded wait) instead of being rejected forever.
TEST(TestTokenBucketRateLimiter, ReserveWithinOversizedRequestAdmissible) {
  TokenBucketRateLimiter bucket;
  // 16MiB against 16MiB/s, zero burst: burst is clamped up to cost -> admitted at once.
  auto wait = bucket.reserveWithin(16_MB, 16_MB, /*burstSeconds=*/0.0, /*maxWait=*/Duration::zero());
  ASSERT_TRUE(wait.has_value());
}

TEST(TestTokenBucketRateLimiter, UnrepresentableFractionalCostRejectsWithoutCharging) {
  TokenBucketRateLimiter bucket;
  ASSERT_FALSE(bucket.reserveWithin(1, std::numeric_limits<double>::min(), 1.0, Duration::zero()));
  auto now = RelativeTime::now();
  ASSERT_TRUE(bucket.idleAt(now));
  ASSERT_TRUE(bucket.reserveWithin(1, 0.5, 1.0, Duration::zero()));
  ASSERT_FALSE(bucket.idleAt(now));
}

// ---- charge policy: forceCharge() ----

// forceCharge consumes shared capacity: normal traffic afterwards sees only the leftover.
TEST(TestTokenBucketRateLimiter, ForceChargeConsumesSharedBudget) {
  TokenBucketRateLimiter bucket;
  // Capacity 10MiB (10MiB/s x 1s). High-priority charges 10MiB -> bucket exhausted.
  bucket.forceCharge(10_MB, 10_MB, /*maxDebtSeconds=*/5.0);

  // A normal request with no wait allowance is now rejected.
  auto rejected = bucket.reserveWithin(1_MB, 10_MB, /*burstSeconds=*/0.0, /*maxWait=*/Duration::zero());
  ASSERT_FALSE(rejected.has_value());

  // But it is admitted when allowed to queue for the refill.
  auto wait = bucket.reserveWithin(1_MB, 10_MB, 0.0, Duration{seconds(5)});
  ASSERT_TRUE(wait.has_value());
  ASSERT_GT(*wait, Duration::zero());
}

// forceCharge never blocks and its debt is clamped: after charging far beyond the budget,
// normal traffic recovers within maxDebtSeconds instead of an unbounded backlog.
TEST(TestTokenBucketRateLimiter, ForceChargeDebtIsClamped) {
  TokenBucketRateLimiter bucket;
  // Charge 100x the per-second rate with a 1s debt cap.
  for (int i = 0; i < 100; ++i) {
    bucket.forceCharge(10_MB, 10_MB, /*maxDebtSeconds=*/1.0);
  }
  // The wait for a normal request is bounded by maxDebt (1s) + its own cost, not ~100s.
  auto wait = bucket.reserveWithin(1_MB, 10_MB, /*burstSeconds=*/0.0, /*maxWait=*/Duration{seconds(3)});
  ASSERT_TRUE(wait.has_value());
  ASSERT_LE(wait->count(), duration_cast<nanoseconds>(2s).count());
}

// rate == 0 or bytes == 0 make forceCharge a no-op.
TEST(TestTokenBucketRateLimiter, ForceChargeNoOpOnZero) {
  TokenBucketRateLimiter bucket;
  bucket.forceCharge(100_GB, /*rate=*/0, 1.0);
  bucket.forceCharge(/*bytes=*/0, 10_MB, 1.0);
  auto wait = bucket.reserveWithin(1_MB, 10_MB, /*burstSeconds=*/1.0, Duration::zero());
  ASSERT_TRUE(wait.has_value());
  ASSERT_EQ(*wait, Duration::zero());
}

}  // namespace
}  // namespace hf3fs::test
