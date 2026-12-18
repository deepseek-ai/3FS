#include <algorithm>
#include <gtest/gtest.h>
#include <random>
#include <vector>

#include "meta_cache_directory/server/ReadSessionTable.h"

namespace hf3fs::meta_cache_directory::server {
namespace {

constexpr uint32_t kTtl = 360;

// Ids of one shard; `sameBucket` keeps the low bits so all of them share a bucket.
std::vector<uint64_t> idsOf(size_t count, bool sameBucket = false, uint64_t first = 0x1000) {
  std::vector<uint64_t> ids;
  const auto shard = ReadSessionLayout::shardOf(first);
  for (uint64_t i = 0; ids.size() < count; ++i) {
    const auto id = sameBucket ? first + (i << ReadSessionLayout::kPartitionBits) : first + i;
    if (ReadSessionLayout::shardOf(id) == shard) ids.push_back(id);
  }
  return ids;
}

TEST(TestReadSessionTable, RecordKeepsTheNewestStampAndIsExact) {
  ReadSessionTable table(kTtl);
  const auto ids = idsOf(3, true);
  table.record(std::span(ids).first(2), 100);
  table.record(std::span(ids).first(1), 150);
  table.record(std::span(ids).first(1), 120);
  EXPECT_EQ(table.find(ids[0]), 150);
  EXPECT_EQ(table.find(ids[1]), 100);
  EXPECT_EQ(table.find(ids[2]), std::nullopt);
  EXPECT_EQ(table.usage().entries, 2);
}

TEST(TestReadSessionTable, SweepDropsEntriesAtTheirExpiry) {
  ReadSessionTable table(kTtl);
  const auto ids = idsOf(2010);
  table.record(std::span(ids).first(1000), 1000);
  table.record(std::span(ids).subspan(1000, 1000), 1500);
  // A report can carry a stamp ahead of the sweep clock.
  table.record(std::span(ids).subspan(2000), 1700);
  EXPECT_EQ(table.sweep(1000 + kTtl - 1).entries, 2010);
  EXPECT_EQ(table.sweep(1000 + kTtl).entries, 1010);
  EXPECT_EQ(table.sweep(1690).entries, 1010);
  EXPECT_EQ(table.find(ids[0]), std::nullopt);
  EXPECT_EQ(table.find(ids[1000]), 1500);
}

TEST(TestReadSessionTable, FullBucketsReclaimExpiredEntriesBeforeGrowing) {
  ReadSessionTable table(kTtl);
  const auto ids = idsOf(128, true);
  const auto old = std::span(ids).first(64);
  const auto fresh = std::span(ids).subspan(64);
  table.record(old, 0);
  const auto grown = table.usage().bytes;
  table.record(fresh, kTtl + 1);
  const auto usage = table.usage();
  EXPECT_EQ(usage.entries, 64);
  EXPECT_LE(usage.bytes, grown);
  for (auto id : fresh) EXPECT_EQ(table.find(id), kTtl + 1);
  for (auto id : old) EXPECT_EQ(table.find(id), std::nullopt);
}

TEST(TestReadSessionTable, InsertsNeverEvictEntriesThatMayBeLive) {
  ReadSessionTable table(kTtl);
  // Receipts are rounded up: four reports at 1000.9s are stamped 1001. A fifth
  // one at 1360.1s is stamped 1361 and fills the bucket, but only 359.2s passed.
  const auto ids = idsOf(5, true);
  table.record(std::span(ids).first(4), 1001);
  table.record(std::span(ids).subspan(4), 1001 + kTtl);
  for (auto id : ids) EXPECT_NE(table.find(id), std::nullopt);
}

TEST(TestReadSessionTable, SpareCapacityStaysBounded) {
  ReadSessionTable table(kTtl);
  const auto fixed = table.usage().bytes;
  // About 30 entries per bucket, inserted in random order. The table ignores the
  // shard bits, so ids of any shard exercise every bucket.
  std::mt19937_64 rng(1);
  std::vector<uint64_t> ids(8'000'000);
  for (auto &id : ids) id = rng() & ReadSessionLayout::kMaxId;
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  std::shuffle(ids.begin(), ids.end(), rng);
  table.record(ids, 1);
  const auto usage = table.sweep(1);
  EXPECT_EQ(usage.entries, ids.size());
  const double perEntry = double(usage.bytes - fixed) / usage.entries;
  EXPECT_GE(perEntry, 8.0);
  EXPECT_LT(perEntry, 10.0);  // 1.25x growth plus small-bucket minimums
}

TEST(TestReadSessionTable, EmptyBucketsReleaseTheirAllocation) {
  ReadSessionTable table(kTtl);
  const auto fixed = table.usage().bytes;
  table.record(idsOf(10'000), 0);
  EXPECT_GT(table.usage().bytes, fixed);
  const auto usage = table.sweep(kTtl);
  EXPECT_EQ(usage.entries, 0);
  EXPECT_EQ(usage.bytes, fixed);
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::server
