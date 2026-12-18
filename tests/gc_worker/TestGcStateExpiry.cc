#include <gtest/gtest.h>

#include "gc_worker/service/GcRules.h"

namespace hf3fs::gc_worker::server {
namespace {

storage::AccessTimestamp makeTimestamp(uint32_t primary, uint32_t secondary = 0) {
  return storage::AccessTimestamp((uint64_t{primary} << 32) | secondary);
}

BlobEntry makeState(uint32_t primary, uint32_t secondary = 0) {
  BlobEntry entry;
  entry.table = "table";
  entry.physicalTable = "physical";
  entry.blobType = BlobType::STATE;
  entry.userType = UserType::WEB;
  entry.accessTimestamp = makeTimestamp(primary, secondary);
  entry.size = 100;
  return entry;
}

TEST(GcStateExpiry, ConfigDefaultsAndDurationValidation) {
  GcRuleConfig config;
  EXPECT_EQ(config.state_max_idle_time(), 0_s);
  ASSERT_TRUE(config.update(toml::parse(R"(state_max_idle_time = "1h")"), false));
  EXPECT_EQ(config.state_max_idle_time(), 1_h);

  EXPECT_FALSE(config.set_state_max_idle_time(0_s - 1_s));
  EXPECT_EQ(config.state_max_idle_time(), 1_h);
  EXPECT_FALSE(config.update(toml::parse(R"(state_max_idle_time = "-1s")"), false));
  EXPECT_EQ(config.state_max_idle_time(), 1_h);
  ASSERT_TRUE(config.set_state_max_idle_time(0_s));
  EXPECT_EQ(config.state_max_idle_time(), 0_s);
}

TEST(GcStateExpiry, RuleDurationCanBeHotUpdatedAndDisabled) {
  GcWorkerConfig config;
  ASSERT_TRUE(config.update(toml::parse(R"(
[[gc_rules]]
tables = ["table"]
state_max_idle_time = "1h"
)"),
                            true));
  ASSERT_EQ(config.gc_rules().size(), 1u);
  EXPECT_EQ(config.gc_rules()[0].state_max_idle_time(), 1_h);

  ASSERT_TRUE(config.update(toml::parse(R"(
[[gc_rules]]
tables = ["table"]
state_max_idle_time = "0s"
)"),
                            true));
  ASSERT_EQ(config.gc_rules().size(), 1u);
  EXPECT_EQ(config.gc_rules()[0].state_max_idle_time(), 0_s);
}

TEST(GcStateExpiry, ZeroDisablesExpiryButStillEnforcesBudget) {
  GcRuleConfig config;
  TableRule rule({"table"}, 100, UserType::ANY, config.state_max_idle_time(), UtcTime::fromSeconds(7200), 600_s);
  const auto state = makeState(0);

  ASSERT_TRUE(rule.canRetain(state));
  rule.applyRetain(state);
  EXPECT_EQ(rule.remaining(), 0u);
  EXPECT_FALSE(rule.canRetain(state));
}

TEST(GcStateExpiry, ExpiryUsesStrictIdleThresholdUnderAmpleBudget) {
  TableRule rule({"table"}, 10000, UserType::ANY, 1_h, UtcTime::fromSeconds(7200), 600_s);

  EXPECT_FALSE(rule.canRetain(makeState(3599)));
  EXPECT_TRUE(rule.canRetain(makeState(3600)));
  EXPECT_TRUE(rule.canRetain(makeState(3601)));
  EXPECT_TRUE(rule.canRetain(makeState(7201)));
  EXPECT_EQ(rule.remaining(), 10000u);
}

TEST(GcStateExpiry, SubsecondDurationAndScanTimePreserveThresholdPrecision) {
  const auto state = makeState(100);
  const auto boundary = UtcTime::fromSeconds(100) + 500_ms;
  TableRule before({"table"}, 100, UserType::ANY, 500_ms, boundary - 1_us, 600_s);
  TableRule at({"table"}, 100, UserType::ANY, 500_ms, boundary, 600_s);
  TableRule after({"table"}, 100, UserType::ANY, 500_ms, boundary + 1_us, 600_s);

  EXPECT_TRUE(before.canRetain(state));
  EXPECT_TRUE(at.canRetain(state));
  EXPECT_FALSE(after.canRetain(state));
}

TEST(GcStateExpiry, OnlyMatchingEffectiveTablesAndUsersExpire) {
  TableRule rule({"table"}, 0, UserType::WEB, 1_h, UtcTime::fromSeconds(7200), 600_s);
  auto state = makeState(100);
  EXPECT_FALSE(rule.canRetain(state));

  state.table = "other";
  state.physicalTable = "table";
  EXPECT_TRUE(rule.canRetain(state));
  rule.applyRetain(state);
  EXPECT_EQ(rule.remaining(), 0u);

  state.table = "table";
  for (auto user : {UserType::API, UserType::UNKNOWN}) {
    state.userType = user;
    EXPECT_TRUE(rule.canRetain(state));
    rule.applyRetain(state);
    EXPECT_EQ(rule.remaining(), 0u);
  }
}

TEST(GcStateExpiry, OtherBlobTypesAndFreshStateStillFollowCapacityBudget) {
  const auto now = UtcTime::fromSeconds(7200);
  for (auto type : {BlobType::BLOCK, BlobType::UNKNOWN, BlobType::ANY}) {
    SCOPED_TRACE(static_cast<int>(type));
    TableRule rule({"table"}, 100, UserType::ANY, 1_h, now, 600_s);
    auto blob = makeState(100);
    blob.blobType = type;
    ASSERT_TRUE(rule.canRetain(blob));
    rule.applyRetain(blob);
    EXPECT_EQ(rule.remaining(), 0u);
    EXPECT_FALSE(rule.canRetain(blob));
  }

  TableRule rule({"table"}, 100, UserType::ANY, 1_h, now, 600_s);
  const auto fresh = makeState(7100);
  ASSERT_TRUE(rule.canRetain(fresh));
  rule.applyRetain(fresh);
  EXPECT_FALSE(rule.canRetain(fresh));
}

TEST(GcStateExpiry, MergedReplicaPrimaryAndValidSecondaryProtectState) {
  const auto now = UtcTime::fromSeconds(7200);
  TableRule rule({"table"}, 10000, UserType::ANY, 1_h, now, 600_s);
  auto state = makeState(100, 200);
  EXPECT_FALSE(rule.canRetain(state));

  // A secondary timestamp younger than the idle limit is ignored once invalid.
  state.mergeAccessStats(makeTimestamp(200, 6599), 3);
  EXPECT_FALSE(rule.canRetain(state));

  state.mergeAccessStats(makeTimestamp(300, 7199), 2);
  state.mergeAccessStats(makeTimestamp(250, 7000), 1);
  EXPECT_EQ(state.accessTimestamp.primaryTs(), 300u);
  EXPECT_EQ(state.accessTimestamp.secondaryTs(), 7199u);
  EXPECT_TRUE(rule.canRetain(state));

  // Once the merged secondary expires, a recent replica primary still protects it.
  TableRule later({"table"}, 10000, UserType::ANY, 1_h, now + 600_s, 600_s);
  EXPECT_FALSE(later.canRetain(state));
  state.mergeAccessStats(makeTimestamp(7100, 300), 2);
  state.mergeAccessStats(makeTimestamp(300, 400), 1);
  EXPECT_EQ(state.accessTimestamp.primaryTs(), 7100u);
  EXPECT_EQ(state.accessTimestamp.secondaryTs(), 7199u);
  EXPECT_TRUE(later.canRetain(state));
}

TEST(GcStateExpiry, SecondaryValidityIncludesBoundaryAndExpiresImmediatelyAfter) {
  const auto now = UtcTime::fromSeconds(7200);
  const auto state = makeState(100, 6600);
  TableRule at({"table"}, 100, UserType::ANY, 1_h, now, 600_s);
  TableRule after({"table"}, 100, UserType::ANY, 1_h, now + 1_us, 600_s);
  TableRule shorterValidity({"table"}, 100, UserType::ANY, 1_h, now, 599_s);

  EXPECT_TRUE(at.canRetain(state));
  EXPECT_FALSE(after.canRetain(state));
  EXPECT_FALSE(shorterValidity.canRetain(state));
}

TEST(GcStateExpiry, EffectiveTimestampUsesMaximumAndStrictIdleBoundary) {
  TableRule rule({"table"}, 10000, UserType::ANY, 60_s, UtcTime::fromSeconds(7200), 600_s);

  EXPECT_TRUE(rule.canRetain(makeState(7190, 7100)));
  EXPECT_TRUE(rule.canRetain(makeState(7100, 7190)));
  EXPECT_FALSE(rule.canRetain(makeState(100, 7139)));
  EXPECT_TRUE(rule.canRetain(makeState(100, 7140)));
  EXPECT_TRUE(rule.canRetain(makeState(100, 7141)));
}

TEST(GcStateExpiry, UnreadStateExpiresRegardlessOfPriorityOrAdjustedEvictionAge) {
  TableRule rule({"table"}, 10000, UserType::ANY, 1_h, UtcTime::fromSeconds(7200), 600_s);
  auto state = makeState(100, 6599);
  state.createTime = UtcTime::fromSeconds(100);
  ASSERT_EQ(state.accessCount, 0u);

  // Large-blob age boosts and retention priority cannot extend the idle limit.
  state.evictAge = -10000;
  state.priority = UINT32_MAX;
  EXPECT_FALSE(rule.canRetain(state));
  state.accessCount = 100;
  state.priority = 0;
  state.evictAge = 10000;
  EXPECT_FALSE(rule.canRetain(state));
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
