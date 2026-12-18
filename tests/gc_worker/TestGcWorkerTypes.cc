#include <algorithm>
#include <gtest/gtest.h>

#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"
#include "gc_worker/service/GcWorkerTypes.h"

namespace hf3fs::gc_worker::server {
namespace {

// ---------------------------------------------------------------------------
// latestAccessTime
// ---------------------------------------------------------------------------

TEST(GcWorkerTypes, LatestAccessTimePrimaryOnly) {
  // primary=200, secondary=100, secondary is stale (far from now) → use primary only.
  uint64_t raw = (uint64_t{200} << 32) | uint64_t{100};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(9999);  // far in the future
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(200));
}

TEST(GcWorkerTypes, LatestAccessTimeSecondaryRecentUsesMax) {
  // primary=100, secondary=300, now=305 → secondary is 5s old, within 600s validity → max(100,300)=300.
  uint64_t raw = (uint64_t{100} << 32) | uint64_t{300};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(305);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(300));
}

TEST(GcWorkerTypes, LatestAccessTimeSecondaryExpiredUsesPrimary) {
  // primary=100, secondary=300, now=1000 → secondary is 700s old, exceeds 600s → use primary=100.
  uint64_t raw = (uint64_t{100} << 32) | uint64_t{300};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(1000);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(100));
}

TEST(GcWorkerTypes, LatestAccessTimeBothZero) {
  storage::AccessTimestamp ts(0);
  auto now = UtcTime::fromSeconds(9999);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime{});
}

TEST(GcWorkerTypes, LatestAccessTimeSecondaryZeroUsesPrimary) {
  // primary=42, secondary=0 → secondary is zero, skip it → use primary=42.
  uint64_t raw = uint64_t{42} << 32;
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(43);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(42));
}

TEST(GcWorkerTypes, LatestAccessTimePrimaryZeroSecondaryRecent) {
  // primary=0, secondary=42, now=43 → secondary recent → max(0,42)=42.
  uint64_t raw = uint64_t{42};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(43);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(42));
}

TEST(GcWorkerTypes, LatestAccessTimePrimaryZeroSecondaryExpired) {
  // primary=0, secondary=42, now=9999 → secondary expired → use primary=0.
  uint64_t raw = uint64_t{42};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(9999);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime{});
}

TEST(GcWorkerTypes, LatestAccessTimeSecondaryExactlyAtBoundary) {
  // primary=100, secondary=300, now=900 → secondary is 600s old, exactly at boundary → still valid (<=).
  uint64_t raw = (uint64_t{100} << 32) | uint64_t{300};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(900);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(300));
}

TEST(GcWorkerTypes, LatestAccessTimeSecondaryJustPastBoundary) {
  // primary=100, secondary=300, now=901 → secondary is 601s old, past boundary → use primary.
  uint64_t raw = (uint64_t{100} << 32) | uint64_t{300};
  storage::AccessTimestamp ts(raw);
  auto now = UtcTime::fromSeconds(901);
  auto result = latestAccessTime(ts, now, 600_s);
  EXPECT_EQ(result, UtcTime::fromSeconds(100));
}

// ---------------------------------------------------------------------------
// BlobEntry (KvCache-oriented)
// ---------------------------------------------------------------------------

TEST(GcWorkerTypes, BlobEntryCarriesTableAndKey) {
  BlobEntry entry;
  entry.table = "my_table";
  entry.blobKey = kvcache::KvBlobKey("key1", "root1", 0);
  entry.size = 4096;
  entry.evictAge = 200;

  EXPECT_EQ(entry.table, "my_table");
  EXPECT_EQ(entry.blobKey.key, "key1");
  EXPECT_EQ(entry.blobKey.root, "root1");
  EXPECT_EQ(entry.size, 4096u);
}

TEST(GcWorkerTypes, BlobEntryDefaultValues) {
  BlobEntry entry;
  EXPECT_TRUE(entry.table.empty());
  EXPECT_TRUE(entry.blobKey.key.empty());
  EXPECT_EQ(entry.size, 0u);
  EXPECT_EQ(entry.evictAge, 0);
}

TEST(GcWorkerTypes, BlobEntryEvictAgeForLruOrdering) {
  // evictAge (seconds) is used for LRU eviction ordering: larger = older = evicted first.
  BlobEntry entry;
  entry.blobKey = kvcache::KvBlobKey("key1", "key1", 0);
  entry.evictAge = 60;
  entry.size = 1024;

  // Updating evictAge to a larger value makes it older / more likely to be evicted.
  entry.evictAge = std::max(entry.evictAge, int64_t{999});
  EXPECT_EQ(entry.evictAge, 999);
}

TEST(GcWorkerTypes, CompactKeyPreservesBinaryKeyRootAndDepthForRemoval) {
  const std::string key("key\0\xff", 5);
  const std::string root("root\0\x80", 6);
  GcBlobKey stored(kvcache::KvBlobKey(key, root, 42));
  kvcache::KvBlobKey restored = stored;
  EXPECT_EQ(restored.key, key);
  EXPECT_EQ(restored.root, root);
  EXPECT_EQ(restored.depth, 42u);
  EXPECT_FALSE(restored.etag.has_value());
  EXPECT_LT(sizeof(GcBlobKey), sizeof(kvcache::KvBlobKey));
}

TEST(GcWorkerTypes, BlobEntriesGrowWithoutRelocationAndSortAcrossBlocks) {
  constexpr size_t count = 10000;
  BlobEntries entries;
  entries.emplace_back();
  auto *first = &entries.front();
  for (size_t i = 1; i < count; ++i) entries.emplace_back();
  EXPECT_EQ(first, &entries.front());

  for (size_t i = 0; i < count; ++i) {
    auto &entry = entries[i];
    entry.blobKey = kvcache::KvBlobKey(std::to_string(i), "root", i);
    entry.etag = std::to_string(i);
    entry.chainId = flat::ChainId(i + 1);
    entry.evictAge = count - i;
    entry.accessCount = i;
    entry.deleteCandidate = (i % 2 == 0);
    entry.removed = (i % 3 == 0);
  }
  std::sort(entries.begin(), entries.end());
  for (size_t i = 0; i < count; ++i) {
    const auto id = count - i - 1;
    const auto &entry = entries[i];
    EXPECT_EQ(entry.blobKey.key, std::to_string(id));
    EXPECT_EQ(entry.blobKey.depth, id);
    EXPECT_EQ(entry.etag, storage::ETag(std::to_string(id)));
    EXPECT_EQ(entry.chainId, flat::ChainId(id + 1));
    EXPECT_EQ(entry.accessCount, id);
    EXPECT_EQ(entry.deleteCandidate, id % 2 == 0);
    EXPECT_EQ(entry.removed, id % 3 == 0);
  }
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
