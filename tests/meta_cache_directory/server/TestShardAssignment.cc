#include <algorithm>
#include <gtest/gtest.h>
#include <set>
#include <vector>

#include "meta_cache_directory/server/MetaCacheDirectoryConfig.h"

namespace hf3fs::meta_cache_directory::server {
namespace {

TEST(TestShardAssignment, SingleNodeOwnsEveryShard) {
  MetaCacheDirectoryConfig config;
  ASSERT_TRUE(config.set_cache_nodes({7}));
  const auto shards = config.ownedShards(7);
  ASSERT_EQ(shards.size(), Layout::shardCount());
  for (uint32_t shard = 0; shard < Layout::shardCount(); ++shard) EXPECT_EQ(shards[shard], shard);
}

TEST(TestShardAssignment, RoundRobinCoversEveryShardExactlyOnce) {
  const std::vector<uint32_t> nodes{10, 20, 30, 40, 50};
  MetaCacheDirectoryConfig config;
  ASSERT_TRUE(config.set_cache_nodes(nodes));
  std::set<uint32_t> seen;
  for (size_t index = 0; index < nodes.size(); ++index) {
    const auto shards = config.ownedShards(nodes[index]);
    ASSERT_FALSE(shards.empty());
    for (auto shard : shards) {
      EXPECT_EQ(shard % nodes.size(), index);
      EXPECT_TRUE(seen.insert(shard).second) << "shard " << shard << " assigned twice";
    }
  }
  EXPECT_EQ(seen.size(), Layout::shardCount());
}

TEST(TestShardAssignment, ShardsPerTableGroupsTheOwnedList) {
  MetaCacheDirectoryConfig config;
  ASSERT_TRUE(config.set_cache_nodes({7}));
  ASSERT_TRUE(config.set_shards_per_table(1));
  auto tables = config.ownedShardTables(7);
  ASSERT_EQ(tables.size(), Layout::shardCount());
  for (const auto &table : tables) ASSERT_EQ(table.size(), 1);

  // A large shards_per_table merges every hosted shard into one table.
  ASSERT_TRUE(config.set_shards_per_table(Layout::shardCount()));
  tables = config.ownedShardTables(7);
  ASSERT_EQ(tables.size(), 1);
  EXPECT_EQ(tables.front(), config.ownedShards(7));
}

TEST(TestShardAssignment, TablesSplitTheOwnedListWithoutLosingShards) {
  MetaCacheDirectoryConfig config;
  ASSERT_TRUE(config.set_cache_nodes({10, 20, 30}));
  ASSERT_TRUE(config.set_shards_per_table(2));
  std::vector<uint32_t> seen;
  for (auto node : {10u, 20u, 30u}) {
    const auto owned = config.ownedShards(node);
    const auto tables = config.ownedShardTables(node);
    ASSERT_EQ(tables.size(), (owned.size() + 1) / 2);
    for (size_t index = 0; index < tables.size(); ++index) {
      EXPECT_EQ(tables[index].size(), std::min<size_t>(2, owned.size() - index * 2));
      seen.insert(seen.end(), tables[index].begin(), tables[index].end());
    }
  }
  std::sort(seen.begin(), seen.end());
  ASSERT_EQ(seen.size(), Layout::shardCount());
  for (uint32_t shard = 0; shard < Layout::shardCount(); ++shard) EXPECT_EQ(seen[shard], shard);
}

TEST(TestShardAssignment, NodeOutsideTheListOwnsNothing) {
  MetaCacheDirectoryConfig config;
  EXPECT_TRUE(config.set_cache_nodes({1, 2, 3}));
  EXPECT_TRUE(config.ownedShards(4).empty());
  EXPECT_FALSE(config.ownedShards(1).empty());
  ASSERT_TRUE(config.set_cache_nodes({}));
  EXPECT_TRUE(config.ownedShards(1).empty());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::server
