#include <gtest/gtest.h>
#include <string_view>

#include "meta/base/Config.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server {

TEST(TestReadSessionConfig, DefaultsCoverTheReportingWindow) {
  Config config;
  EXPECT_EQ(config.read_sessions().ttl(), 6_min);
  EXPECT_EQ(config.gc().normal_gc_min_delay(), 10_min);
  // A 5min report gap plus control-record propagation and the query/commit window.
  EXPECT_GT(config.read_sessions().ttl(), 5_min + 30_s);
  ASSERT_OK(config.overallValidate());
  ASSERT_TRUE(config.read_sessions().set_enable(true));
  ASSERT_OK(config.overallValidate());
}

TEST(TestReadSessionConfig, RejectsShortTtlAndPreservesThePreviousValue) {
  ReadSessionConfig config;
  for (auto value : {"0s", "1min", "359s"}) {
    const auto update = fmt::format("ttl = '{}'", value);
    EXPECT_FALSE(config.atomicallyUpdate(std::string_view(update), false));
    EXPECT_EQ(config.ttl(), 6_min);
  }
  EXPECT_FALSE(config.set_ttl(1_s * (1ull << 31)));
  ASSERT_OK(config.atomicallyUpdate(std::string_view("ttl = '6min'"), false));
}

TEST(TestReadSessionConfig, ParsingRejectsDelayEqualToTheSafetyBoundary) {
  Config config;
  ASSERT_ERROR(config.update(toml::parse(R"(
    read_sessions.enable = true
    gc.normal_gc_min_delay = '400s'
  )"),
                             false),
               StatusCode::kConfigValidateFailed);

  ASSERT_TRUE(config.gc().set_normal_gc_min_delay(401_s));
  ASSERT_OK(config.overallValidate());
}

TEST(TestReadSessionConfig, GrowingTtlRequiresUpdatingTheGcDelayTogether) {
  Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.enable = true"), false));
  ASSERT_ERROR(config.atomicallyUpdate(std::string_view("read_sessions.ttl = '10min'"), false),
               StatusCode::kConfigValidateFailed);
  EXPECT_EQ(config.read_sessions().ttl(), 6_min);
  EXPECT_EQ(config.gc().normal_gc_min_delay(), 10_min);

  ASSERT_OK(config.atomicallyUpdate(std::string_view(R"(
    read_sessions.ttl = '10min'
    gc.normal_gc_min_delay = '11min'
  )"),
                                    false));
  EXPECT_EQ(config.read_sessions().ttl(), 10_min);
  EXPECT_EQ(config.gc().normal_gc_min_delay(), 11_min);
}

TEST(TestReadSessionConfig, DisabledProtectionDoesNotConstrainOrdinaryGcDelay) {
  Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view("gc.normal_gc_min_delay = '0s'"), false));
  ASSERT_OK(config.overallValidate());
  ASSERT_ERROR(config.atomicallyUpdate(std::string_view("read_sessions.enable = true"), false),
               StatusCode::kConfigValidateFailed);
  EXPECT_FALSE(config.read_sessions().enable());
}

TEST(TestReadSessionConfig, ProtectionSwitchIsHotUpdatableUnderTheSameDelayCheck) {
  Config config;
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.enable = true"), true));
  EXPECT_TRUE(config.read_sessions().enable());
  // The report windows and the GC floor stay startup settings.
  for (auto update :
       {"read_sessions.ttl = '7min'", "read_sessions.max_report_age = '1min'", "gc.normal_gc_min_delay = '11min'"}) {
    SCOPED_TRACE(update);
    ASSERT_ERROR(config.atomicallyUpdate(std::string_view(update), true), StatusCode::kConfigUpdateFailed);
  }
  EXPECT_EQ(config.read_sessions().ttl(), 6_min);
  EXPECT_EQ(config.read_sessions().max_report_age(), 30_s);
  EXPECT_EQ(config.gc().normal_gc_min_delay(), 10_min);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("read_sessions.enable = false"), true));
  EXPECT_FALSE(config.read_sessions().enable());

  // A node started below the floor refuses the switch and keeps running unprotected.
  ASSERT_OK(config.atomicallyUpdate(std::string_view("gc.normal_gc_min_delay = '400s'"), false));
  ASSERT_ERROR(config.atomicallyUpdate(std::string_view("read_sessions.enable = true"), true),
               StatusCode::kConfigValidateFailed);
  EXPECT_FALSE(config.read_sessions().enable());
}

}  // namespace hf3fs::meta::server
