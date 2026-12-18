#include <gtest/gtest.h>

#include "gc_worker/service/GcRules.h"

namespace hf3fs::gc_worker::server {
namespace {

BlobEntry makeUnknownBlob(const std::string &table, uint64_t size, UserType userType = UserType::API) {
  BlobEntry entry;
  entry.table = table;
  entry.physicalTable = table;
  entry.isUndefinedTable = true;
  entry.userType = userType;
  entry.size = size;
  return entry;
}

TEST(GcUnknownTableRules, ConfigDefaultsAndHotUpdates) {
  GcRuleConfig rule;
  EXPECT_FALSE(rule.match_undefined_tables());
  EXPECT_FALSE(BlobEntry{}.isUndefinedTable);

  GcWorkerConfig config;
  ASSERT_TRUE(config.update(toml::parse(R"(
[[gc_rules]]
match_undefined_tables = true
capacity_ratio = 0.1
)"),
                            true));
  ASSERT_EQ(config.gc_rules().size(), 1u);
  EXPECT_TRUE(config.gc_rules()[0].match_undefined_tables());
  EXPECT_TRUE(config.gc_rules()[0].tables().empty());
  EXPECT_DOUBLE_EQ(config.gc_rules()[0].capacity_ratio(), 0.1);

  ASSERT_TRUE(config.update(toml::parse(R"(
[[gc_rules]]
match_undefined_tables = false
capacity_ratio = 0.1
)"),
                            true));
  ASSERT_EQ(config.gc_rules().size(), 1u);
  EXPECT_FALSE(config.gc_rules()[0].match_undefined_tables());
}

TEST(GcUnknownTableRules, DefaultFlagDoesNotMatchOtherTableNames) {
  TableRule rule({"configured"}, 10, UserType::ANY, 0_s, UtcTime::fromSeconds(7200), 600_s);
  const auto unknown = makeUnknownBlob("unexpected", 100);
  EXPECT_TRUE(rule.canRetain(unknown));
  rule.applyRetain(unknown);
  EXPECT_EQ(rule.remaining(), 10u);

  // Explicit names continue to match, even when their physical table is undefined.
  const auto named = makeUnknownBlob("configured", 11);
  EXPECT_FALSE(rule.canRetain(named));
}

TEST(GcUnknownTableRules, NamedAndUndefinedTablesShareOneBudget) {
  TableRule rule({"configured"}, 100, UserType::ANY, 0_s, UtcTime::fromSeconds(7200), 600_s, true);
  auto configured = makeUnknownBlob("configured", 60);
  configured.isUndefinedTable = false;
  ASSERT_TRUE(rule.canRetain(configured));
  rule.applyRetain(configured);
  EXPECT_EQ(rule.remaining(), 40u);

  const auto unknown = makeUnknownBlob("unexpected1", 40);
  ASSERT_TRUE(rule.canRetain(unknown));
  rule.applyRetain(unknown);
  EXPECT_EQ(rule.remaining(), 0u);
  EXPECT_FALSE(rule.canRetain(makeUnknownBlob("unexpected2", 1)));
  configured.size = 1;
  EXPECT_FALSE(rule.canRetain(configured));
}

TEST(GcUnknownTableRules, UndefinedClassificationUsesPhysicalTableNotVirtualName) {
  TableRule rule({}, 0, UserType::ANY, 0_s, UtcTime::fromSeconds(7200), 600_s, true);
  BlobEntry virtualTable;
  virtualTable.table = "virtual_name_not_in_kvcache_config";
  virtualTable.physicalTable = "configured";
  virtualTable.size = 100;
  EXPECT_TRUE(rule.canRetain(virtualTable));
  rule.applyRetain(virtualTable);
  EXPECT_EQ(rule.remaining(), 0u);

  auto unknown = makeUnknownBlob("unexpected", 100);
  unknown.table = "configured";
  EXPECT_FALSE(rule.canRetain(unknown));
}

TEST(GcUnknownTableRules, UserTypeStillFiltersMatchingAndBudgetAccounting) {
  TableRule rule({}, 100, UserType::API, 0_s, UtcTime::fromSeconds(7200), 600_s, true);
  const auto web = makeUnknownBlob("unexpected", 200, UserType::WEB);
  EXPECT_TRUE(rule.canRetain(web));
  rule.applyRetain(web);
  EXPECT_EQ(rule.remaining(), 100u);

  const auto api = makeUnknownBlob("unexpected", 100, UserType::API);
  ASSERT_TRUE(rule.canRetain(api));
  rule.applyRetain(api);
  EXPECT_EQ(rule.remaining(), 0u);
  EXPECT_FALSE(rule.canRetain(api));
  EXPECT_TRUE(rule.canRetain(web));
}

TEST(GcUnknownTableRules, StateExpiryAppliesWithinUndefinedScope) {
  TableRule rule({}, 10000, UserType::WEB, 1_h, UtcTime::fromSeconds(7200), 600_s, true);
  auto state = makeUnknownBlob("unexpected", 100, UserType::WEB);
  state.blobType = BlobType::STATE;
  state.accessTimestamp = storage::AccessTimestamp(uint64_t{3599} << 32);
  EXPECT_FALSE(rule.canRetain(state));

  state.isUndefinedTable = false;
  EXPECT_TRUE(rule.canRetain(state));
  state.isUndefinedTable = true;
  state.blobType = BlobType::BLOCK;
  EXPECT_TRUE(rule.canRetain(state));
  state.blobType = BlobType::STATE;
  state.userType = UserType::API;
  EXPECT_TRUE(rule.canRetain(state));

  state.userType = UserType::WEB;
  state.accessTimestamp = storage::AccessTimestamp(uint64_t{3600} << 32);
  EXPECT_TRUE(rule.canRetain(state));
  state.accessTimestamp = storage::AccessTimestamp((uint64_t{3599} << 32) | uint64_t{7199});
  EXPECT_TRUE(rule.canRetain(state));
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
