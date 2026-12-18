#include <chrono>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>

#include "common/utils/Size.h"
#include "common/utils/SysResource.h"
#include "storage/service/UserQosLimiter.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

using namespace std::chrono;
using Op = UserQosLimiter::Op;
using Priority = UserQosLimiter::Priority;

UserQosLimiter::Budget makeBudget(uint64_t bytesPerSec,
                                  uint64_t iops,
                                  double burstSeconds = 1.0,
                                  double maxDebtSeconds = 3.0,
                                  Duration maxWait = Duration{milliseconds(500)},
                                  bool shareReadWrite = false,
                                  uint64_t floorBytesPerSec = 0,
                                  uint64_t floorIops = 0,
                                  uint64_t userBytesPerSec = 0) {
  return UserQosLimiter::Budget{
      .bytesPerSec = bytesPerSec,
      .iops = iops,
      .burstSeconds = burstSeconds,
      .maxDebtSeconds = maxDebtSeconds,
      .maxWait = maxWait,
      .shareReadWrite = shareReadWrite,
      .floorBytesPerSec = floorBytesPerSec,
      .floorIops = floorIops,
      .userBytesPerSec = userBytesPerSec,
  };
}

// Both dimensions disabled (0) -> always admitted with zero wait, for every class.
TEST(TestUserQosLimiter, DisabledBudgetsAdmitEverything) {
  UserQosLimiter limiter;
  limiter.init(2);
  auto budget = makeBudget(0, 0);
  for (auto priority : {Priority::kHigh, Priority::kMedium, Priority::kLow}) {
    for (int i = 0; i < 100; ++i) {
      auto wait = limiter.admit(Op::kRead, priority, 0, 100_GB, 10000, budget);
      ASSERT_TRUE(wait.has_value());
      ASSERT_EQ(*wait, Duration::zero());
    }
  }
}

// Out-of-range disk index fails open (no crash, no wait).
TEST(TestUserQosLimiter, OutOfRangeDiskFailsOpen) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(1_MB, 10);
  for (auto priority : {Priority::kHigh, Priority::kMedium, Priority::kLow}) {
    auto wait = limiter.admit(Op::kRead, priority, /*diskIndex=*/7, 100_GB, 10000, budget);
    ASSERT_TRUE(wait.has_value());
    ASSERT_EQ(*wait, Duration::zero());
  }
}

// The bytes dimension alone can reject a queueing class: expected wait beyond maxWait.
TEST(TestUserQosLimiter, BytesDimensionRejectsBeyondMaxWait) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(1_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration{milliseconds(100)});
  // Capacity ~1MiB; 100MiB needs ~99s of wait -> rejected.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 100_MB, 1, budget).has_value());
}

// The IOPS dimension alone can reject even when bytes are within budget.
TEST(TestUserQosLimiter, IopsDimensionRejectsBeyondMaxWait) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(0, /*iops=*/10, /*burstSeconds=*/1.0, 3.0, Duration{milliseconds(100)});
  // Capacity ~10 IOs; 1000 IOs need ~99s of wait -> rejected.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_KB, 5, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_KB, 1000, budget).has_value());
}

// The returned wait is the max of the two dimensions.
TEST(TestUserQosLimiter, WaitIsMaxOfDimensions) {
  UserQosLimiter limiter;
  limiter.init(1);
  // bytes: 10MiB/s, iops: 10/s, no burst, generous maxWait.
  auto budget = makeBudget(10_MB, 10, /*burstSeconds=*/0.0, 3.0, Duration{seconds(30)});
  // 1MiB + 10 IOs: bytes cost ~0.1s, IOs cost ~1s -> wait dominated by IOPS (~1s window).
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 10, budget).has_value());
  auto wait = limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 10, budget);
  ASSERT_TRUE(wait.has_value());
  ASSERT_GE(wait->count(), duration_cast<nanoseconds>(milliseconds(500)).count());
}

// Read and write budgets are independent buckets.
TEST(TestUserQosLimiter, ReadWriteIndependence) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(1_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero());
  // Drain the low-class read bucket.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
  // The write bucket is untouched.
  ASSERT_TRUE(limiter.admit(Op::kWrite, Priority::kLow, 0, 1_MB, 1, budget).has_value());
}

// Each disk has independent buckets.
TEST(TestUserQosLimiter, PerDiskIndependence) {
  UserQosLimiter limiter;
  limiter.init(2);
  auto budget = makeBudget(1_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero());
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 1, 1_MB, 1, budget).has_value());
}

TEST(TestUserQosLimiter, PerUserBandwidthCap) {
  UserQosLimiter limiter;
  limiter.init(2);
  auto budget = makeBudget(10_MB,
                           0,
                           /*burstSeconds=*/1.0,
                           3.0,
                           Duration::zero(),
                           false,
                           0,
                           0,
                           /*userBytesPerSec=*/2_MB);

  // One uid cannot exceed its cap by issuing concurrent requests.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 2_MB, 1, budget, 100).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget, 100).has_value());
  // Another uid, another disk, and the other operation have independent buckets.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 2_MB, 1, budget, 101).has_value());
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 1, 2_MB, 1, budget, 100).has_value());
  ASSERT_TRUE(limiter.admit(Op::kWrite, Priority::kLow, 0, 2_MB, 1, budget, 100).has_value());
}

TEST(TestUserQosLimiter, PerUserIopsCap) {
  UserQosLimiter::Config config;
  constexpr std::string_view rule = R"(
    [[disk_rules]]
    model = 'disk'
    read_iops_per_disk = 1
    write_bytes_per_disk = '1MB'
    write_iops_per_disk = 2
  )";
  ASSERT_OK(config.atomicallyUpdate(rule));
  config.set_max_user_bandwidth_ratio(0.5);
  config.set_burst_seconds(10.0);
  config.set_low_max_wait_time(Duration::zero());
  config.set_medium_max_wait_time(Duration::zero());
  UserQosLimiter limiter;
  limiter.init(config, {"disk"});
  auto budgetFor = [&](Op op, Priority priority) {
    const auto base = UserQosLimiter::makeBudget(config, priority);
    return UserQosLimiter::budgetForDisk(base, op, 0, limiter.diskRatesSnapshot());
  };
  const auto read = budgetFor(Op::kRead, Priority::kLow);
  auto write = budgetFor(Op::kWrite, Priority::kMedium);

  // A 10-second burst at 0.5 IOPS allows five reads per uid. The disk can serve ten.
  ASSERT_EQ(read.userIops, 0.5);
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 0, 5, read, 100));
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 0, 5, read, 100));
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 0, 5, read, 101));

  // The same uid has an independent write allowance until reads and writes share a bucket.
  ASSERT_TRUE(limiter.admit(Op::kWrite, Priority::kMedium, 0, 1_KB, 5, write, 100));
  const auto sharedRule = std::string(rule) + "\nshare_read_write_bucket = true";
  ASSERT_OK(config.atomicallyUpdate(std::string_view(sharedRule)));
  write = budgetFor(Op::kWrite, Priority::kMedium);
  ASSERT_FALSE(limiter.admit(Op::kWrite, Priority::kMedium, 0, 1_KB, 5, write, 100));
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kHigh, 0, 0, 5, read, 100));
}

TEST(TestUserQosLimiter, HighPriorityBypassesPerUserBandwidthCap) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB,
                           0,
                           /*burstSeconds=*/1.0,
                           3.0,
                           Duration::zero(),
                           false,
                           0,
                           0,
                           /*userBytesPerSec=*/1_MB);
  for (int i = 0; i < 10; ++i) {
    auto wait = limiter.admit(Op::kRead, Priority::kHigh, 0, 1_MB, 1, budget, 100);
    ASSERT_TRUE(wait.has_value());
    ASSERT_EQ(*wait, Duration::zero());
  }
}

TEST(TestUserQosLimiter, PerUserBandwidthCapSharesReadWriteBucket) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB,
                           0,
                           /*burstSeconds=*/1.0,
                           3.0,
                           Duration::zero(),
                           /*shareReadWrite=*/true,
                           0,
                           0,
                           /*userBytesPerSec=*/2_MB);
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 2_MB, 1, budget, 100).has_value());
  ASSERT_FALSE(limiter.admit(Op::kWrite, Priority::kLow, 0, 1_MB, 1, budget, 100).has_value());
}

// High priority charges both queueing classes: medium and low afterwards are both
// squeezed to the leftover capacity.
TEST(TestUserQosLimiter, HighSqueezesMediumAndLow) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero());
  // High eats the entire ~10MiB capacity, with zero wait.
  auto wait = limiter.admit(Op::kRead, Priority::kHigh, 0, 10_MB, 1, budget);
  ASSERT_TRUE(wait.has_value());
  ASSERT_EQ(*wait, Duration::zero());
  // Requests of both queueing classes that cannot wait are rejected.
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
  // With a queueing allowance they are admitted after a bounded wait.
  auto queueing = makeBudget(10_MB, 0, 1.0, 3.0, Duration{seconds(5)});
  auto mediumWait = limiter.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, queueing);
  ASSERT_TRUE(mediumWait.has_value());
  ASSERT_GT(*mediumWait, Duration::zero());
}

TEST(TestUserQosLimiter, ForwardedWritesChargeBothQueueingClasses) {
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    model = 'disk'
    write_bytes_per_disk = '10MB'
    write_iops_per_disk = 10
  )"}));
  config.set_medium_max_wait_time(Duration::zero());
  config.set_low_max_wait_time(Duration::zero());
  config.set_medium_guaranteed_iops_per_disk(0);
  config.set_low_guaranteed_iops_per_disk(0);
  UserQosLimiter limiter;
  limiter.init(config, {"disk"});

  limiter.accountForwardedWrite(config, 0, 40_MB, 40);

  const auto rates = limiter.diskRatesSnapshot();
  for (auto priority : {Priority::kMedium, Priority::kLow}) {
    const auto base = UserQosLimiter::makeBudget(config, priority);
    const auto budget = UserQosLimiter::budgetForDisk(base, Op::kWrite, 0, rates);
    EXPECT_FALSE(limiter.admitClass(Op::kWrite, priority, 0, 1_MB, 0, budget));
    EXPECT_FALSE(limiter.admitClass(Op::kWrite, priority, 0, 0, 1, budget));
  }
}

TEST(TestUserQosLimiter, ForwardedWritesUseRuleSharingPerDisk) {
  using Media = SysResource::DiskMediaType;
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    low_max_wait_time = '0s'

    [[disk_rules]]
    media_type = 'HDD'
    read_bytes_per_disk = '20MB'
    write_bytes_per_disk = '10MB'
    share_read_write_bucket = true

    [[disk_rules]]
    model = 'independent'
    read_bytes_per_disk = '20MB'
    write_bytes_per_disk = '10MB'

    [[disk_rules]]
    model = 'read-limited'
    read_bytes_per_disk = '20MB'
    share_read_write_bucket = true
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"shared", "independent", "read-limited"}, {Media::HDD, Media::SSD, Media::SSD});

  for (uint32_t diskIndex = 0; diskIndex < 3; ++diskIndex) {
    limiter.accountForwardedWrite(config, diskIndex, 40_MB, 0);
  }

  const auto rates = limiter.diskRatesSnapshot();
  auto admit = [&](Op op, uint32_t diskIndex) {
    const auto base = UserQosLimiter::makeBudget(config, Priority::kLow);
    const auto budget = UserQosLimiter::budgetForDisk(base, op, diskIndex, rates);
    return limiter.admitClass(op, Priority::kLow, diskIndex, 1_MB, 0, budget);
  };
  EXPECT_FALSE(admit(Op::kRead, 0));
  EXPECT_EQ(admit(Op::kRead, 1), Duration::zero());
  EXPECT_FALSE(admit(Op::kWrite, 1));
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, 2, rates));
  EXPECT_EQ(admit(Op::kRead, 2), Duration::zero());
}

// Medium charges the low bucket (cascade), but not vice versa: low consumption never
// affects medium's own bucket.
TEST(TestUserQosLimiter, MediumSqueezesLowButNotViceVersa) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero());

  // Medium eats the entire capacity: admitted (its own bucket was full) and cascaded into
  // the low bucket.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kMedium, 0, 10_MB, 1, budget).has_value());
  // Low with no wait allowance is rejected.
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());

  // Fresh limiter: low eats the entire capacity; medium is unaffected (zero wait).
  UserQosLimiter limiter2;
  limiter2.init(1);
  ASSERT_TRUE(limiter2.admit(Op::kRead, Priority::kLow, 0, 10_MB, 1, budget).has_value());
  auto mediumWait = limiter2.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, budget);
  ASSERT_TRUE(mediumWait.has_value());
  ASSERT_EQ(*mediumWait, Duration::zero());
}

// A rejected medium request must not cascade into the low bucket: the low class only
// yields to traffic that actually runs.
TEST(TestUserQosLimiter, RejectedMediumDoesNotChargeLow) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(1_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero());
  // Drain medium's own bucket.
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, budget).has_value());
  // This medium request is rejected -> must not touch the low bucket.
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, budget).has_value());
  // Low still sees only the first (admitted) medium request: the low bucket carries ~1s
  // of debt, so a small low request is admitted within a ~1.2s allowance.
  auto wait = limiter.admit(Op::kRead,
                            Priority::kLow,
                            0,
                            100_KB,
                            1,
                            makeBudget(1_MB, 0, 1.0, 3.0, Duration{milliseconds(1200)}));
  ASSERT_TRUE(wait.has_value());
  // ~0.1s wait (only the admitted medium's debt); a cascaded rejection would show ~1.1s.
  ASSERT_LE(wait->count(), duration_cast<nanoseconds>(milliseconds(500)).count());
}

// High-priority debt is clamped: even after charging far beyond the budget, queueing
// classes recover within maxDebtSeconds.
TEST(TestUserQosLimiter, ChargeDebtClamped) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB, 0, /*burstSeconds=*/0.0, /*maxDebtSeconds=*/1.0, Duration{seconds(3)});
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kHigh, 0, 10_MB, 1, budget).has_value());
  }
  for (auto priority : {Priority::kMedium, Priority::kLow}) {
    auto wait = limiter.admit(Op::kRead, priority, 0, 1_MB, 1, budget);
    ASSERT_TRUE(wait.has_value());
    ASSERT_LE(wait->count(), duration_cast<nanoseconds>(seconds(2)).count());
  }
}

// share_read_write_bucket: reads and writes charge the same buckets, so consumption of
// one op throttles the other (HDD: same spindle).
TEST(TestUserQosLimiter, SharedBucketCouplesReadAndWrite) {
  auto budget = makeBudget(10_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero(), /*shareReadWrite=*/true);

  // Reads exhaust the shared capacity -> writes are throttled.
  UserQosLimiter limiter;
  limiter.init(1);
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 10_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kWrite, Priority::kLow, 0, 1_MB, 1, budget).has_value());

  // And vice versa: writes exhaust the shared capacity -> reads are throttled.
  UserQosLimiter limiter2;
  limiter2.init(1);
  ASSERT_TRUE(limiter2.admit(Op::kWrite, Priority::kLow, 0, 10_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter2.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
}

// In shared mode each op keeps its own rate: bucket debt is in time units, so the mixed
// constraint is read_bytes/read_rate + write_bytes/write_rate <= 1 per second.
TEST(TestUserQosLimiter, SharedBucketMixedRates) {
  UserQosLimiter limiter;
  limiter.init(1);
  // read: 10MiB/s, write: 5MiB/s, capacity = 1s of time-debt (burst 1.0).
  auto readBudget = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero(), /*shareReadWrite=*/true);
  auto writeBudget = makeBudget(5_MB, 0, 1.0, 3.0, Duration::zero(), /*shareReadWrite=*/true);

  // 5MiB of writes cost 1s at the write rate -> the shared bucket is full...
  ASSERT_TRUE(limiter.admit(Op::kWrite, Priority::kLow, 0, 5_MB, 1, writeBudget).has_value());
  // ...so even a small read (0.1s at the read rate) is rejected without a wait allowance,
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, readBudget).has_value());
  // but admitted after a bounded wait.
  auto queueingRead = makeBudget(10_MB, 0, 1.0, 3.0, Duration{seconds(5)}, /*shareReadWrite=*/true);
  auto wait = limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, queueingRead);
  ASSERT_TRUE(wait.has_value());
  ASSERT_GT(*wait, Duration::zero());
}

// The priority cascade spans both ops in shared mode: high-priority writes squeeze
// low-priority reads.
TEST(TestUserQosLimiter, SharedBucketCascadeAcrossOps) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero(), /*shareReadWrite=*/true);
  ASSERT_EQ(*limiter.admit(Op::kWrite, Priority::kHigh, 0, 10_MB, 1, budget), Duration::zero());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, budget).has_value());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
}

// Guaranteed floor: under sustained high-priority saturation the cascaded path rejects,
// but the class keeps making progress at its private floor rate.
TEST(TestUserQosLimiter, FloorGuaranteesProgressUnderHighSaturation) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto highBudget = makeBudget(10_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero());
  // Pin the shared buckets at the debt cap (sustained high saturation).
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kHigh, 0, 10_MB, 1, highBudget).has_value());
  }

  // Without a floor, low is starved.
  auto noFloor = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, noFloor).has_value());

  // With a 1MiB/s floor (capacity ~1MiB), a 1MiB low request is admitted at once...
  auto withFloor = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero(), false, /*floorBytesPerSec=*/1_MB);
  auto wait = limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, withFloor);
  ASSERT_TRUE(wait.has_value());
  ASSERT_EQ(*wait, Duration::zero());
  // ...but the floor itself is rate-limited: an immediate second 1MiB request is rejected.
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, withFloor).has_value());
}

TEST(TestUserQosLimiter, ByteFloorStillChargesSharedIops) {
  UserQosLimiter limiter;
  limiter.init(1);
  const auto high = makeBudget(10_MB, 10, 1.0, 3.0, Duration::zero());
  ASSERT_EQ(limiter.admit(Op::kRead, Priority::kHigh, 0, 40_MB, 0, high), Duration::zero());

  const auto low = makeBudget(10_MB, 10, 1.0, 3.0, Duration::zero(), false, /*floorBytesPerSec=*/2_MB, /*floorIops=*/0);
  ASSERT_EQ(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 10, low), Duration::zero());
  EXPECT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 10, low));
}

TEST(TestUserQosLimiter, DefaultIopsFloorIsRateLimited) {
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    burst_seconds = 1.0
    low_max_wait_time = '0s'

    [[disk_rules]]
    read_iops_per_disk = 100
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"disk"});
  const auto rates = limiter.diskRatesSnapshot();
  auto budgetFor = [&](Priority priority) {
    return UserQosLimiter::budgetForDisk(UserQosLimiter::makeBudget(config, priority), Op::kRead, 0, rates);
  };
  ASSERT_EQ(limiter.admit(Op::kRead, Priority::kHigh, 0, 0, 300, budgetFor(Priority::kHigh)), Duration::zero());
  const auto low = budgetFor(Priority::kLow);
  ASSERT_EQ(limiter.admit(Op::kRead, Priority::kLow, 0, 0, 10, low), Duration::zero());
  EXPECT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 0, 10, low));
}

// The shared budget stays fully borrowable: a lone class can consume budget + its own
// floor, in that order (idle leftover capacity is consumed before the private guarantee).
TEST(TestUserQosLimiter, LoneClassReachesBudgetPlusOwnFloor) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto budget = makeBudget(10_MB, 0, /*burstSeconds=*/1.0, 3.0, Duration::zero(), false, /*floorBytesPerSec=*/2_MB);
  // 10MiB through the cascaded path (bucket capacity)...
  ASSERT_EQ(*limiter.admit(Op::kRead, Priority::kLow, 0, 10_MB, 1, budget), Duration::zero());
  // ...then 2MiB more through the floor.
  ASSERT_EQ(*limiter.admit(Op::kRead, Priority::kLow, 0, 2_MB, 1, budget), Duration::zero());
  // Both exhausted -> rejected.
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, budget).has_value());
}

// Floors are strictly private: medium (floor unset) cannot borrow low's floor.
TEST(TestUserQosLimiter, FloorIsNotBorrowable) {
  UserQosLimiter limiter;
  limiter.init(1);
  auto highBudget = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero());
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kHigh, 0, 10_MB, 1, highBudget).has_value());
  }
  // Medium has no floor -> rejected, even though low's floor bucket is untouched.
  auto mediumBudget = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero());
  ASSERT_FALSE(limiter.admit(Op::kRead, Priority::kMedium, 0, 1_MB, 1, mediumBudget).has_value());
  // Low's guarantee is intact.
  auto lowBudget = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero(), false, /*floorBytesPerSec=*/1_MB);
  ASSERT_TRUE(limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, lowBudget).has_value());
}

// Floor-admitted medium traffic still cascades into the low bucket: the disk time is
// really spent, so low must see it.
TEST(TestUserQosLimiter, FloorAdmittedMediumStillChargesLow) {
  UserQosLimiter limiter;
  limiter.init(1);
  // budget 10MiB/s, capacity 10MiB; medium floor 5MiB/s, capacity 5MiB.
  auto mediumBudget = makeBudget(10_MB, 0, 1.0, 3.0, Duration::zero(), false, /*floorBytesPerSec=*/5_MB);
  // 10MiB via cascade + 5MiB via floor; both cascade into the low bucket.
  ASSERT_EQ(*limiter.admit(Op::kRead, Priority::kMedium, 0, 10_MB, 1, mediumBudget), Duration::zero());
  ASSERT_EQ(*limiter.admit(Op::kRead, Priority::kMedium, 0, 5_MB, 1, mediumBudget), Duration::zero());
  // Low bucket debt is now ~1.5s (15MiB at 10MiB/s, burst 1s -> ~0.5s past burst). A 1MiB
  // low request needs ~0.6s of wait; if the floor-admitted 5MiB had NOT cascaded the wait
  // would be ~0.1s.
  auto lowBudget = makeBudget(10_MB, 0, 1.0, 3.0, Duration{seconds(2)});
  auto wait = limiter.admit(Op::kRead, Priority::kLow, 0, 1_MB, 1, lowBudget);
  ASSERT_TRUE(wait.has_value());
  ASSERT_GE(wait->count(), duration_cast<nanoseconds>(milliseconds(400)).count());
}

// classify(): high wins over medium; unknown uids are low.
TEST(TestUserQosLimiter, Classify) {
  UserQosLimiter::Config config;
  config.set_high_priority_uids(std::set<uint32_t>{1, 2});
  config.set_medium_priority_uids(std::set<uint32_t>{2, 3});
  ASSERT_EQ(UserQosLimiter::classify(config, 1), Priority::kHigh);
  ASSERT_EQ(UserQosLimiter::classify(config, 2), Priority::kHigh);  // high wins.
  ASSERT_EQ(UserQosLimiter::classify(config, 3), Priority::kMedium);
  ASSERT_EQ(UserQosLimiter::classify(config, 4), Priority::kLow);
}

TEST(TestUserQosLimiter, DiskRuleBudgetsUseClassConfigAndUserRatio) {
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    model = 'disk'
    read_iops_per_disk = 100
    write_bytes_per_disk = '1MB'
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"disk", "other"});
  const auto rates = limiter.diskRatesSnapshot();
  ASSERT_TRUE(UserQosLimiter::rateEnabled(Op::kRead, rates));
  ASSERT_TRUE(UserQosLimiter::rateEnabled(Op::kWrite, rates));
  ASSERT_TRUE(UserQosLimiter::rateEnabled(Op::kRead, 0, rates));
  ASSERT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, 1, rates));

  config.set_medium_max_wait_time(300_ms);
  config.set_low_max_wait_time(1_s);
  auto diskBudget = [&](Op op, Priority priority) {
    return UserQosLimiter::budgetForDisk(UserQosLimiter::makeBudget(config, priority), op, 0, rates);
  };
  ASSERT_EQ(diskBudget(Op::kRead, Priority::kMedium).userIops, 0);
  config.set_max_user_bandwidth_ratio(0.25);

  const auto readBudget = diskBudget(Op::kRead, Priority::kMedium);
  ASSERT_EQ(readBudget.bytesPerSec, 0);
  ASSERT_EQ(readBudget.iops, 100);
  ASSERT_EQ(readBudget.floorIops, 10);
  ASSERT_EQ(diskBudget(Op::kRead, Priority::kLow).floorIops, 10);
  ASSERT_EQ(readBudget.maxWait, 300_ms);
  ASSERT_FALSE(readBudget.shareReadWrite);   // default off.
  ASSERT_EQ(readBudget.userBytesPerSec, 0);  // read bytes budget is disabled.
  ASSERT_EQ(readBudget.userIops, 25);
  const auto writeBudget = diskBudget(Op::kWrite, Priority::kLow);
  ASSERT_EQ(writeBudget.bytesPerSec, 1_MB);
  ASSERT_EQ(writeBudget.iops, 0);
  ASSERT_EQ(writeBudget.maxWait, 1_s);
  ASSERT_EQ(writeBudget.userBytesPerSec, 256_KB);
  ASSERT_EQ(writeBudget.userIops, 0);

  config.set_medium_guaranteed_bytes_per_disk(2_MB);
  config.set_medium_guaranteed_iops_per_disk(20);
  config.set_low_guaranteed_bytes_per_disk(256_KB);
  config.set_low_guaranteed_iops_per_disk(20);
  const auto mediumFloor = diskBudget(Op::kRead, Priority::kMedium);
  ASSERT_EQ(mediumFloor.floorBytesPerSec, 0);
  ASSERT_EQ(mediumFloor.floorIops, 20);
  const auto lowFloor = diskBudget(Op::kWrite, Priority::kLow);
  ASSERT_EQ(lowFloor.floorBytesPerSec, 256_KB);
  ASSERT_EQ(lowFloor.floorIops, 0);
  auto highBudget = UserQosLimiter::makeBudget(config, Priority::kHigh);
  ASSERT_EQ(highBudget.floorBytesPerSec, 0);  // high never uses a floor.
  ASSERT_EQ(highBudget.floorIops, 0);
}

TEST(TestUserQosLimiter, DiskRulesReloadWithoutInheritingEarlierBudgets) {
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    max_user_bandwidth_ratio = 0.5

    [[disk_rules]]
    model = 'DISK-MODEL-A'
    read_bytes_per_disk = '20MB'
    write_iops_per_disk = 8

    [[disk_rules]]
    model = 'DISK-MODEL-B'
    read_iops_per_disk = 12
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"DISK-MODEL-A", "DISK-MODEL-B", "another model"});
  const auto initialRates = limiter.diskRatesSnapshot();
  EXPECT_TRUE(UserQosLimiter::rateEnabled(Op::kRead, initialRates));
  EXPECT_TRUE(UserQosLimiter::rateEnabled(Op::kWrite, initialRates));

  const auto base = UserQosLimiter::makeBudget(config, Priority::kLow);
  const auto firstDiskRead = UserQosLimiter::budgetForDisk(base, Op::kRead, 0, initialRates);
  const auto secondDiskRead = UserQosLimiter::budgetForDisk(base, Op::kRead, 1, initialRates);
  const auto firstDiskWrite = UserQosLimiter::budgetForDisk(base, Op::kWrite, 0, initialRates);
  EXPECT_EQ(firstDiskRead.bytesPerSec, 20_MB);
  EXPECT_EQ(firstDiskRead.userBytesPerSec, 10_MB);
  EXPECT_EQ(secondDiskRead.iops, 12);
  EXPECT_EQ(secondDiskRead.userIops, 6);
  EXPECT_EQ(firstDiskWrite.iops, 8);

  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    read_bytes_per_disk = '8MB'

    [[disk_rules]]
    read_iops_per_disk = 7

    [[disk_rules]]
    model = 'DISK-MODEL-A'
    read_iops_per_disk = 10

    [[disk_rules]]
    model = 'DISK-MODEL-B'
  )"}));
  const auto updatedRates = limiter.diskRatesSnapshot();
  const auto updatedFirstDisk = UserQosLimiter::budgetForDisk(base, Op::kRead, 0, updatedRates);
  EXPECT_EQ(updatedFirstDisk.bytesPerSec, 0);
  EXPECT_EQ(updatedFirstDisk.userBytesPerSec, 0);
  EXPECT_EQ(updatedFirstDisk.iops, 10);
  EXPECT_EQ(updatedFirstDisk.userIops, 5);
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kRead, 1, updatedRates));
  const auto fallback = UserQosLimiter::budgetForDisk(base, Op::kRead, 2, updatedRates);
  EXPECT_EQ(fallback.bytesPerSec, 0);
  EXPECT_EQ(fallback.iops, 7);
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, updatedRates));
  EXPECT_EQ(UserQosLimiter::budgetForDisk(base, Op::kRead, 0, initialRates).bytesPerSec, 20_MB);
}

TEST(TestUserQosLimiter, DiskRulesUseLastMatchRegardlessOfSelectorSpecificity) {
  using Media = SysResource::DiskMediaType;
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    model = 'DISK-SERIES-A1'
    read_iops_per_disk = 10

    [[disk_rules]]
    model_prefix = 'DISK-'
    media_type = 'SSD'
    read_bytes_per_disk = '14MB'

    [[disk_rules]]
    model_prefix = 'DISK-SERIES'
    read_bytes_per_disk = '17MB'

    [[disk_rules]]
    model_prefix = 'DISK-'
    media_type = 'SSD'
    read_bytes_per_disk = '18MB'

    [[disk_rules]]
    model_prefix = 'DISK-'
    media_type = 'HDD'
    read_bytes_per_disk = '13MB'

    [[disk_rules]]
    media_type = 'UNKNOWN'
    read_iops_per_disk = 11

    [[disk_rules]]
    model = 'DISK-SERIES-A2'
    read_iops_per_disk = 20
  )"}));
  UserQosLimiter limiter;
  limiter.init(config,
               {"DISK-SERIES-A1", "DISK-SERIES-A1", "DISK-SERIES-A2", "unclassified", "other"},
               {Media::HDD, Media::SSD, Media::HDD, Media::UNKNOWN, Media::HDD});

  const auto rates = limiter.diskRatesSnapshot();
  const auto base = UserQosLimiter::makeBudget(config, Priority::kLow);
  auto expectBudget = [&](uint32_t diskIndex, uint64_t bytes, uint64_t iops) {
    const auto budget = UserQosLimiter::budgetForDisk(base, Op::kRead, diskIndex, rates);
    EXPECT_EQ(budget.bytesPerSec, bytes) << "disk " << diskIndex;
    EXPECT_EQ(budget.iops, iops) << "disk " << diskIndex;
  };
  expectBudget(0, 13_MB, 0);
  expectBudget(1, 18_MB, 0);
  expectBudget(2, 0, 20);
  expectBudget(3, 0, 11);
  expectBudget(4, 0, 0);
}

TEST(TestUserQosLimiter, InvalidDiskRulesLeavePublishedPolicyAlone) {
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    model = 'HDD'
    read_bytes_per_disk = '8MB'
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"HDD"});

  for (std::string_view rule : {"[[disk_rules]]\nmodel = 'HDD'\nmodel_prefix = 'HD'",
                                "[[disk_rules]]\nmodel_prefix = ' '",
                                "[[disk_rules]]\nmedia_type = 'NVME'",
                                "[[disk_rules]]\nmodel = 'HDD'\nbypass_disk_qos = true",
                                "[[disk_rules]]\nread_bytes_per_disk = '0'",
                                "[[disk_rules]]\nwrite_bytes_per_disk = '0'",
                                "[[disk_rules]]\nread_iops_per_disk = 0",
                                "[[disk_rules]]\nwrite_iops_per_disk = 0"}) {
    SCOPED_TRACE(rule);
    EXPECT_FALSE(config.atomicallyUpdate(rule));
    const auto base = UserQosLimiter::makeBudget(config, Priority::kLow);
    const auto rates = limiter.diskRatesSnapshot();
    EXPECT_EQ(UserQosLimiter::budgetForDisk(base, Op::kRead, 0, rates).bytesPerSec, 8_MB);
  }
}

TEST(TestUserQosLimiter, DiskLimitsRequireRulesAndIgnoreDeprecatedGlobalSettings) {
  using Media = SysResource::DiskMediaType;
  UserQosLimiter::Config config;
  config.set_low_fair_queue_depth(1);
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    excluded_disk_indices = [1, 2]
    read_bytes_per_disk = '8MB'
    read_iops_per_disk = 10
    write_bytes_per_disk = '8MB'
    write_iops_per_disk = 10
    share_read_write_bucket = true
    high_max_concurrent_writes = 2
    medium_max_concurrent_writes = 3
    low_max_concurrent_writes = 4
    low_max_wait_time = '0s'
    max_debt_seconds = 30.0
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"SSD", "HDD", "unclassified"}, {Media::SSD, Media::HDD, Media::UNKNOWN});
  const auto initialRates = limiter.diskRatesSnapshot();
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kRead, initialRates));
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, initialRates));
  limiter.accountForwardedWrite(config, 0, 80_MB, 0);

  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    media_type = 'SSD'
    write_bytes_per_disk = '16MB'

    [[disk_rules]]
    media_type = 'UNKNOWN'
    share_read_write_bucket = true
  )"}));
  const auto updatedRates = limiter.diskRatesSnapshot();
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kRead, updatedRates));
  EXPECT_TRUE(UserQosLimiter::rateEnabled(Op::kWrite, updatedRates));
  EXPECT_TRUE(UserQosLimiter::rateEnabled(Op::kWrite, 0, updatedRates));
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, 1, updatedRates));
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, 2, updatedRates));
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, 0, initialRates));
  const auto base = UserQosLimiter::makeBudget(config, Priority::kLow);
  const auto budget = UserQosLimiter::budgetForDisk(base, Op::kWrite, 0, updatedRates);
  EXPECT_EQ(budget.bytesPerSec, 16_MB);
  EXPECT_EQ(budget.iops, 0);
  EXPECT_FALSE(budget.shareReadWrite);
  EXPECT_EQ(limiter.admitClass(Op::kWrite, Priority::kLow, 0, 1_MB, 0, budget), Duration::zero());
  limiter.accountForwardedWrite(config, 0, 80_MB, 0);
  EXPECT_FALSE(limiter.admitClass(Op::kWrite, Priority::kLow, 0, 1_MB, 0, budget));

  ASSERT_OK(config.atomicallyUpdate(std::string_view{"disk_rules = []"}));
  const auto resetRates = limiter.diskRatesSnapshot();
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kRead, resetRates));
  EXPECT_FALSE(UserQosLimiter::rateEnabled(Op::kWrite, resetRates));
  EXPECT_TRUE(UserQosLimiter::rateEnabled(Op::kWrite, 0, updatedRates));
}

TEST(TestUserQosLimiter, ModelRatesKeepSeparateDiskDebtAcrossReload) {
  UserQosLimiter::Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    low_max_wait_time = '0s'
    max_debt_seconds = 30.0

    [[disk_rules]]
    model = 'DISK-MODEL-A'
    read_bytes_per_disk = '8MB'
    write_bytes_per_disk = '4MB'
    share_read_write_bucket = true
  )"}));
  UserQosLimiter limiter;
  limiter.init(config, {"DISK-MODEL-A", "DISK-MODEL-A"});
  limiter.accountForwardedWrite(config, 0, 40_MB, 0);

  auto admit = [&](uint32_t diskIndex) {
    const auto base = UserQosLimiter::makeBudget(config, Priority::kLow);
    const auto budget = UserQosLimiter::budgetForDisk(base, Op::kRead, diskIndex, limiter.diskRatesSnapshot());
    return limiter.admitClass(Op::kRead, Priority::kLow, diskIndex, 1_MB, 0, budget);
  };
  EXPECT_FALSE(admit(0));
  EXPECT_EQ(admit(1), Duration::zero());

  ASSERT_OK(config.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    model = 'DISK-MODEL-A'
    read_bytes_per_disk = '12MB'
    write_bytes_per_disk = '10MB'
    share_read_write_bucket = true
  )"}));
  EXPECT_FALSE(admit(0));
  EXPECT_EQ(admit(1), Duration::zero());
}

TEST(TestUserQosLimiter, FairCostUsesTheLimitingDiskDimension) {
  const auto nominal = makeBudget(0, 100);
  const auto small = UserQosLimiter::fairCost(4_KB, 1, nominal);
  EXPECT_GT(UserQosLimiter::fairCost(4_KB, 8, nominal), small);
  EXPECT_GT(UserQosLimiter::fairCost(8_MB, 1, nominal), small);

  const auto budget = makeBudget(8_MB, 4);
  EXPECT_EQ(UserQosLimiter::fairCost(4_KB, 2, budget), static_cast<uint64_t>((500_ms).count()));
  EXPECT_EQ(UserQosLimiter::fairCost(8_MB, 1, budget), static_cast<uint64_t>((1_s).count()));
}

TEST(TestUserQosLimiter, RequestRemainingTimeCapsMaxWait) {
  UserQosLimiter::Config config;
  config.set_medium_max_wait_time(300_ms);
  config.set_low_max_wait_time(1_s);

  auto configCapped = UserQosLimiter::makeBudget(config, Priority::kMedium, 1_s);
  ASSERT_EQ(configCapped.maxWait, 300_ms);

  auto timeoutCapped = UserQosLimiter::makeBudget(config, Priority::kLow, 500_ms);
  ASSERT_EQ(timeoutCapped.maxWait, 400_ms);

  auto noTimeout = UserQosLimiter::makeBudget(config, Priority::kLow);
  ASSERT_EQ(noTimeout.maxWait, 1_s);
}

}  // namespace
}  // namespace hf3fs::storage::test
