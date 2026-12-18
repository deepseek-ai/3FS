#include <gtest/gtest.h>
#include <string_view>

#include "client/kvcache/KvCacheClient.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::kvcache {
namespace {

constexpr std::string_view kOneTable = R"(
[[table_configs]]
name = "table_a"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1
)";

constexpr std::string_view kTwoTables = R"(
[[table_configs]]
name = "table_a"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1

[[table_configs]]
name = "table_b"
chains_per_tree = 8
cr_chain_table_id = 2
cr_chain_table_version = 1
max_tolerated_failures = 1

[table_configs.per_blob_ec_group]
enabled = true
chain_table_id = 3
chain_table_version = 1
data_fragments = 4
parity_fragments = 2
cr_group_size = 1
)";

TEST(KvCacheTableConfigsTest, ColdInit) {
  KvCacheClientConfig config;
  ASSERT_TRUE(config.update(kOneTable, /*isHotUpdate=*/false));
  const auto &tables = config.table_configs();
  ASSERT_EQ(tables.size(), 1);
  ASSERT_EQ(tables[0].name(), "table_a");
  ASSERT_EQ(tables[0].chains_per_tree(), 4u);
}

// The key scenario this design exists for: a table added at runtime carries
// non-hot-updatable fields (name, chains_per_tree, ...), which used to fail with
// "Not support hot update" under CONFIG_OBJ_ARRAY. With the vector item every
// element is rebuilt from defaults, so hot-adding works.
TEST(KvCacheTableConfigsTest, HotAddNewTable) {
  KvCacheClientConfig config;
  ASSERT_TRUE(config.update(kOneTable, /*isHotUpdate=*/false));

  ASSERT_TRUE(config.atomicallyUpdate(kTwoTables, /*isHotUpdate=*/true));
  const auto &tables = config.table_configs();
  ASSERT_EQ(tables.size(), 2);
  ASSERT_EQ(tables[0].name(), "table_a");
  ASSERT_EQ(tables[1].name(), "table_b");
  ASSERT_EQ(tables[1].chains_per_tree(), 8u);
  ASSERT_EQ(tables[1].cr_chain_table_id(), flat::ChainTableId(2));
  ASSERT_EQ(tables[1].max_tolerated_failures(), std::optional<uint32_t>(1));
  // Nested sub-config of the hot-added table is populated as well.
  ASSERT_TRUE(tables[1].per_blob_ec_group().enabled());
  ASSERT_EQ(tables[1].per_blob_ec_group().chain_table_id(), flat::ChainTableId(3));
  ASSERT_EQ(tables[1].per_blob_ec_group().data_fragments(), 4u);
}

TEST(KvCacheTableConfigsTest, HotRemoveTable) {
  KvCacheClientConfig config;
  ASSERT_TRUE(config.update(kTwoTables, /*isHotUpdate=*/false));

  ASSERT_TRUE(config.atomicallyUpdate(kOneTable, /*isHotUpdate=*/true));
  const auto &tables = config.table_configs();
  ASSERT_EQ(tables.size(), 1);
  ASSERT_EQ(tables[0].name(), "table_a");
}

TEST(KvCacheTableConfigsTest, HotUpdateExistingTableField) {
  KvCacheClientConfig config;
  ASSERT_TRUE(config.update(kOneTable, /*isHotUpdate=*/false));

  constexpr std::string_view updated = R"(
[[table_configs]]
name = "table_a"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1
max_tolerated_failures = 2
)";
  ASSERT_TRUE(config.atomicallyUpdate(updated, /*isHotUpdate=*/true));
  const auto &tables = config.table_configs();
  ASSERT_EQ(tables.size(), 1);
  ASSERT_EQ(tables[0].max_tolerated_failures(), std::optional<uint32_t>(2));
}

// Cross-element invariant lives in the vector-level checker.
TEST(KvCacheTableConfigsTest, RejectDuplicateNames) {
  constexpr std::string_view dup = R"(
[[table_configs]]
name = "table_a"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1

[[table_configs]]
name = "table_a"
chains_per_tree = 8
cr_chain_table_id = 2
cr_chain_table_version = 1
)";
  KvCacheClientConfig config;
  auto result = config.update(dup, /*isHotUpdate=*/false);
  ASSERT_FALSE(result);
  ASSERT_EQ(result.error().code(), StatusCode::kConfigValidateFailed);
}

// Per-element required fields are enforced by KvTableConfig::overallValidate,
// which runs at the end of each element rebuild; the failure surfaces as a
// config update error for the table_configs item.
TEST(KvCacheTableConfigsTest, RejectMissingName) {
  constexpr std::string_view noName = R"(
[[table_configs]]
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1
)";
  KvCacheClientConfig config;
  auto result = config.update(noName, /*isHotUpdate=*/false);
  ASSERT_FALSE(result);
  ASSERT_EQ(result.error().code(), StatusCode::kConfigUpdateFailed);
}

TEST(KvCacheTableConfigsTest, RejectMissingChainsPerTree) {
  constexpr std::string_view noChains = R"(
[[table_configs]]
name = "table_a"
cr_chain_table_id = 1
cr_chain_table_version = 1
)";
  KvCacheClientConfig config;
  auto result = config.update(noChains, /*isHotUpdate=*/false);
  ASSERT_FALSE(result);
  ASSERT_EQ(result.error().code(), StatusCode::kConfigUpdateFailed);
}

// A rejected hot update must leave the previous config fully intact.
TEST(KvCacheTableConfigsTest, RejectedHotUpdateKeepsOldTables) {
  KvCacheClientConfig config;
  ASSERT_TRUE(config.update(kOneTable, /*isHotUpdate=*/false));

  constexpr std::string_view bad = R"(
[[table_configs]]
name = "table_a"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1

[[table_configs]]
name = "table_b"
cr_chain_table_id = 2
cr_chain_table_version = 1
)";
  ASSERT_FALSE(config.atomicallyUpdate(bad, /*isHotUpdate=*/true));
  const auto &tables = config.table_configs();
  ASSERT_EQ(tables.size(), 1);
  ASSERT_EQ(tables[0].name(), "table_a");
}

std::string ecSpreadConfig(uint32_t stripe = 300,
                           uint32_t group = 3,
                           uint32_t factor = 3,
                           const std::string &mapper = "hash_v3",
                           bool randomGroup = false,
                           bool randomMode = false) {
  return fmt::format(R"(
[[table_configs]]
name = "spread"
chain_mapper = "{}"
chains_per_tree = {}
cr_chain_table_id = 1
cr_chain_table_version = 1
[table_configs.per_blob_ec_group]
enabled = true
chain_table_id = 2
chain_table_version = 1
data_fragments = 4
parity_fragments = 2
cr_group_size = {}
ec_spread_factor = {}
random_group_id = {}
random_mode_select = {}
)",
                     mapper,
                     stripe,
                     group,
                     factor,
                     randomGroup,
                     randomMode);
}

TEST(KvCacheTableConfigsTest, EcSpreadValidation) {
  KvCacheClientConfig cfg;
  ASSERT_TRUE(cfg.update(std::string_view(ecSpreadConfig()), false));
  EXPECT_EQ(cfg.table_configs()[0].per_blob_ec_group().ec_spread_factor(), 3u);
  for (const auto &bad : {ecSpreadConfig(250),
                          ecSpreadConfig(300, 0),
                          ecSpreadConfig(300, 3, 0),
                          ecSpreadConfig(300, 3, 3, "hash_v1"),
                          ecSpreadConfig(300, 3, 3, "hash_v3", true),
                          ecSpreadConfig(300, 3, 3, "hash_v3", false, true)}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(cfg.atomicallyUpdate(std::string_view(bad), true));
    EXPECT_EQ(cfg.table_configs()[0].chains_per_tree(), 300u);
    EXPECT_EQ(cfg.table_configs()[0].per_blob_ec_group().ec_spread_factor(), 3u);
  }
  for (const auto &field : {"cr_chain_table_id", "cr_chain_table_version"}) {
    auto bad = ecSpreadConfig();
    auto original = std::string(field) + " = 1";
    bad.replace(bad.find(original), original.size(), std::string(field) + " = 0");
    EXPECT_FALSE(cfg.atomicallyUpdate(std::string_view(bad), true)) << field;
    auto tables = cfg.table_configs();
    if (std::string_view(field) == "cr_chain_table_id")
      tables.front().set_cr_chain_table_id(flat::ChainTableId(0));
    else
      tables.front().set_cr_chain_table_version(flat::ChainTableVersion(0));
    EXPECT_FALSE(cfg.set_table_configs(tables)) << field;
  }
  // F=1 preserves the existing allocator's support for non-partitioned mappers.
  ASSERT_TRUE(cfg.atomicallyUpdate(std::string_view(ecSpreadConfig(250, 3, 1, "hash_v1")), true));
  EXPECT_EQ(cfg.table_configs()[0].per_blob_ec_group().ec_spread_factor(), 1u);
  auto legacy = cfg.table_configs();
  legacy.front().set_cr_chain_table_version(flat::ChainTableVersion(0));
  EXPECT_TRUE(cfg.set_table_configs(legacy));  // F=1 retains latest-version support.
}

}  // namespace
}  // namespace hf3fs::kvcache
