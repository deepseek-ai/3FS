#include <gtest/gtest.h>
#include <set>
#include <vector>

#include "meta_cache_directory/common/ReadSessionLayout.h"

namespace hf3fs::meta_cache_directory {
namespace {

using L = ReadSessionLayout;

TEST(TestReadSessionLayout, PermutationIsABijection) {
  std::vector<bool> seen(size_t{1} << L::kPartitionBits);
  for (uint32_t x = 0; x < seen.size(); ++x) {
    const auto y = L::permute(x);
    ASSERT_LT(y, seen.size());
    ASSERT_FALSE(seen[y]) << x;
    seen[y] = true;
  }
}

TEST(TestReadSessionLayout, LocationKeepsEveryIdBit) {
  // Pinned values: changing the mapping requires a new format version.
  static_assert(L::locate(0).shard == 0 && L::locate(0).bucket == 0 && L::locate(0).key == 0);
  const auto max = L::locate(L::kMaxId);
  EXPECT_EQ(max.key, UINT32_MAX);
  EXPECT_LT(max.shard, Layout::shardCount());
  EXPECT_LT(max.bucket, L::bucketsPerShard());
  // The same low bits always land in the same bucket; the key carries the rest.
  const auto low = L::locate(12345);
  const auto high = L::locate((uint64_t{77} << L::kPartitionBits) | 12345);
  EXPECT_EQ(low.shard, high.shard);
  EXPECT_EQ(low.bucket, high.bucket);
  EXPECT_EQ(low.key, 0u);
  EXPECT_EQ(high.key, 77u);
}

TEST(TestReadSessionLayout, StridedIdsSpreadOverShards) {
  // Files created between directories share low bits; the permutation still spreads them.
  for (uint64_t stride : {1, 2, 4, 64, 4096}) {
    std::set<uint32_t> shards;
    for (uint64_t i = 0; i < 4096; ++i) shards.insert(L::shardOf(0x1000 + i * stride));
    EXPECT_GE(shards.size(), 120u) << stride;
  }
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory
