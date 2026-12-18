#include <cstdlib>
#include <ctime>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>

#include "common/utils/UtcTime.h"

namespace hf3fs::tests {
namespace {

TEST(BootClock, MatchesNativeBoottime) {
  timespec before{};
  timespec after{};
  ASSERT_EQ(clock_gettime(CLOCK_BOOTTIME, &before), 0);
  auto now = BootClock::now().time_since_epoch();
  ASSERT_EQ(clock_gettime(CLOCK_BOOTTIME, &after), 0);

  EXPECT_GE(now, std::chrono::seconds(before.tv_sec) + std::chrono::nanoseconds(before.tv_nsec));
  EXPECT_LE(now, std::chrono::seconds(after.tv_sec) + std::chrono::nanoseconds(after.tv_nsec));
}

TEST(UtcTime, testConvert) {
  UtcTime now = UtcClock::now();
  int64_t us = now.toMicroseconds();
  UtcTime utc = UtcTime::fromMicroseconds(us);

  ASSERT_EQ(us, utc.toMicroseconds());
}

class ScopedTimezone {
 public:
  explicit ScopedTimezone(const char *tz) {
    if (const char *old = ::getenv("TZ")) {
      old_ = old;
    }
    ::setenv("TZ", tz, 1);
    ::tzset();
  }
  ~ScopedTimezone() {
    if (old_.has_value()) {
      ::setenv("TZ", old_->c_str(), 1);
    } else {
      ::unsetenv("TZ");
    }
    ::tzset();
  }

 private:
  std::optional<std::string> old_;
};

void checkReadableRoundTrip(int64_t us) {
  auto t = UtcTime::fromMicroseconds(us);
  auto str = t.serdeToReadable();
  auto parsed = UtcTime::serdeFromReadable(str);
  ASSERT_TRUE(parsed) << parsed.error().describe();
  // serdeToReadable only keeps millisecond precision.
  ASSERT_EQ(parsed->toMicroseconds(), us / 1000 * 1000) << "str: " << str;
}

TEST(UtcTime, testSerdeReadableRoundTripDuringDst) {
  ScopedTimezone tz("America/New_York");
  checkReadableRoundTrip(1'752'000'000'123'456);  // 2025-07-08, DST in effect
}

TEST(UtcTime, testSerdeReadableRoundTripOutsideDst) {
  ScopedTimezone tz("America/New_York");
  checkReadableRoundTrip(1'735'000'000'987'000);  // 2024-12-24, standard time
}

TEST(UtcTime, testSerdeReadableRoundTripUtc) {
  ScopedTimezone tz("UTC");
  checkReadableRoundTrip(1'752'000'000'000'000);
}

TEST(UtcTime, testSerdeFromReadableInvalid) {
  ASSERT_FALSE(UtcTime::serdeFromReadable("not a time"));
  auto na = UtcTime::serdeFromReadable("N/A");
  ASSERT_TRUE(na);
  ASSERT_EQ(na->toMicroseconds(), 0);
}

TEST(UtcTime, castGranularityFloors) {
  ASSERT_EQ(UtcTime::fromMicroseconds(2'500'000).castGranularity(1_s).toMicroseconds(), 2'000'000);
  ASSERT_EQ(UtcTime::fromMicroseconds(-1'500'000).castGranularity(1_s).toMicroseconds(), -2'000'000);
  ASSERT_EQ(UtcTime::fromMicroseconds(-2'000'000).castGranularity(1_s).toMicroseconds(), -2'000'000);
  ASSERT_EQ(UtcTime::fromMicroseconds(-1).castGranularity(1_us).toMicroseconds(), -1);
  // At the ends of the range: no overflow, and below the lowest multiple the next one up.
  constexpr auto kMin = std::numeric_limits<int64_t>::min();
  constexpr auto kMax = std::numeric_limits<int64_t>::max();
  ASSERT_EQ(UtcTime::fromMicroseconds(kMax).castGranularity(1_s).toMicroseconds(), 9'223'372'036'854'000'000);
  ASSERT_EQ(UtcTime::fromMicroseconds(kMin).castGranularity(1_s).toMicroseconds(), -9'223'372'036'854'000'000);
  ASSERT_EQ(UtcTime::fromMicroseconds(kMin + 1'000'000).castGranularity(1_s).toMicroseconds(),
            -9'223'372'036'854'000'000);
}

}  // namespace
}  // namespace hf3fs::tests
