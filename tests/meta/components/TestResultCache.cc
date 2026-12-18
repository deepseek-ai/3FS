#include <array>
#include <gtest/gtest.h>
#include <numeric>
#include <thread>
#include <vector>

#include "meta/components/ResultCache.h"

namespace hf3fs::meta::server {
namespace {

using Cache = ResultCache;

Cache::Key key(uint64_t client = 1) {
  // A common request UUID intentionally puts these keys in the same shard.
  return {Uuid::from(client, 1), Uuid::from(2, 2), Cache::Method::Sync, InodeId(123), flat::Uid(456)};
}

meta::Inode inode(size_t chains = 0) {
  meta::Inode result(InodeId(123));
  auto &file = result.asFile();
  if (chains) {
    std::vector<uint32_t> indexes(chains);
    std::iota(indexes.begin(), indexes.end(), 1u);
    file.layout = Layout::newChainList(ChainTableId(1), ChainTableVersion(1), 4 << 20, std::move(indexes));
  } else {
    file.layout = Layout::newChainRange(ChainTableId(1), ChainTableVersion(1), 4 << 20, 128, 1);
  }
  file.length = 123456789;
  file.truncateVer = 12;
  file.dynStripe = 32;
  result.acl = Acl{flat::Uid(456), flat::Gid(789), Permission(0644)};
  return result;
}

}  // namespace

TEST(TestResultCache, RoundTripOwnsCompleteResult) {
  Cache cache;
  auto expected = inode(128);
  expected.asFile().secondaryLayout = inode(1024).asFile().layout;
  expected.asFile().physicalSize = 987654321;
  expected.nlink = 3;
  expected.atime = UtcTime::now();
  auto original = expected;
  const auto now = SteadyTime{};
  ASSERT_TRUE(cache.put(key(), expected, now));

  expected.asFile().length++;
  auto cached = cache.get(key(), now);
  ASSERT_TRUE(cached);
  EXPECT_EQ(*cached, original);
  cached->asFile().length++;
  EXPECT_EQ(cache.get(key(), now), original);
  EXPECT_EQ(cache.size(), 1);
}

TEST(TestResultCache, DuplicateAndHitsDoNotRefreshOrReplace) {
  Cache cache;
  const auto now = SteadyTime{};
  auto original = inode();
  ASSERT_TRUE(cache.put(key(), original, now));
  EXPECT_EQ(cache.get(key(), now + 9_min), original);
  auto changed = original;
  changed.asFile().length++;
  EXPECT_FALSE(cache.put(key(), changed, now + 9_min));
  EXPECT_EQ(cache.get(key(), now + 10_min - 1_ns), original);
  EXPECT_FALSE(cache.get(key(), now + 10_min));
  EXPECT_EQ(cache.size(), 0);
}

TEST(TestResultCache, TtlIsCappedAndZeroDisables) {
  const auto now = SteadyTime{};
  Cache capped(Cache::kDefaultMaxEntries, 1_h);
  ASSERT_TRUE(capped.put(key(), inode(), now));
  EXPECT_FALSE(capped.get(key(), now + 10_min));

  Cache shortTtl(Cache::kDefaultMaxEntries, 1_s);
  ASSERT_TRUE(shortTtl.put(key(), inode(), now));
  EXPECT_TRUE(shortTtl.get(key(), now + 1_s - 1_ns));
  EXPECT_FALSE(shortTtl.get(key(), now + 1_s));

  Cache disabledByTtl(Cache::kDefaultMaxEntries, 0_s);
  Cache disabledByCount(0);
  for (auto *cache : {&disabledByTtl, &disabledByCount}) {
    EXPECT_FALSE(cache->put(key(), inode(), now));
    EXPECT_FALSE(cache->get(key(), now));
    EXPECT_EQ(cache->pruneExpired(now), 0);
    EXPECT_EQ(cache->size(), 0);
  }
}

TEST(TestResultCache, KeySeparatesRequestAndOperationIdentity) {
  Cache cache;
  const auto now = SteadyTime{};
  auto original = inode();
  ASSERT_TRUE(cache.put(key(), original, now));
  auto different = std::vector<Cache::Key>(5, key());
  different[0].clientId = Uuid::from(100, 1);
  different[1].requestId = Uuid::from(100, 2);
  different[2].method = Cache::Method::Close;
  different[3].inode = InodeId(124);
  different[4].user = flat::Uid(457);
  for (const auto &other : different) {
    EXPECT_FALSE(cache.get(other, now));
    auto value = original;
    value.id = other.inode;
    value.asFile().length++;
    ASSERT_TRUE(cache.put(other, value, now));
    EXPECT_EQ(cache.get(other, now), value);
  }
  EXPECT_EQ(cache.get(key(), now), original);
  EXPECT_EQ(cache.size(), different.size() + 1);
}

TEST(TestResultCache, InvalidIdentitiesBypassCache) {
  Cache cache;
  const auto now = SteadyTime{};
  auto invalid = std::vector<Cache::Key>(4, key());
  invalid[0].clientId = Uuid::zero();
  invalid[1].requestId = Uuid::zero();
  invalid[2].method = static_cast<Cache::Method>(42);
  invalid[3].inode = InodeId(124);
  for (const auto &other : invalid) {
    EXPECT_FALSE(cache.put(other, inode(), now));
    EXPECT_FALSE(cache.get(other, now));
  }
  EXPECT_EQ(cache.size(), 0);
}

TEST(TestResultCache, EntryCountEvictsLeastRecentlyUsed) {
  const auto now = SteadyTime{};
  auto value = inode();
  Cache cache(Cache::kNumShards * 2);
  ASSERT_TRUE(cache.put(key(1), value, now));
  ASSERT_TRUE(cache.put(key(2), value, now));
  EXPECT_TRUE(cache.get(key(1), now));
  ASSERT_TRUE(cache.put(key(3), value, now + 1_s));
  EXPECT_TRUE(cache.get(key(1), now + 1_s));
  EXPECT_FALSE(cache.get(key(2), now + 1_s));
  EXPECT_TRUE(cache.get(key(3), now + 1_s));
  EXPECT_EQ(cache.size(), 2);
}

TEST(TestResultCache, GlobalEntryCountIncludesUnevenShardQuotas) {
  const auto now = SteadyTime{};
  const size_t maxEntries = Cache::kNumShards + 1;
  Cache cache(maxEntries);
  Cache oneEntry(1);
  std::array<std::optional<Cache::Key>, Cache::kNumShards> requests;
  Shards<int, Cache::kNumShards> shardPositions;
  size_t shards = 0;
  for (size_t i = 1; i < 100000 && shards < Cache::kNumShards; i++) {
    auto request = key();
    request.requestId = Uuid::from(i, i);
    auto shard = shardPositions.position(request.requestId);
    if (!requests[shard]) {
      requests[shard] = request;
      shards++;
    }
  }
  ASSERT_EQ(shards, Cache::kNumShards);
  auto value = inode();
  for (size_t shard = 0; shard < requests.size(); shard++) {
    auto request = *requests[shard];
    // A one-entry global budget leaves all other shards disabled.
    EXPECT_EQ(oneEntry.put(request, value, now), shard == 0);
    for (size_t client = 1; client <= 4; client++) {
      request.clientId = Uuid::from(client, 1);
      ASSERT_TRUE(cache.put(request, value, now));
      EXPECT_LE(cache.size(), maxEntries);
    }
    request.clientId = Uuid::from(3, 1);
    EXPECT_EQ(cache.get(request, now).has_value(), shard == 0);
    request.clientId = Uuid::from(4, 1);
    EXPECT_TRUE(cache.get(request, now));
  }
  EXPECT_EQ(cache.size(), maxEntries);
  EXPECT_EQ(oneEntry.size(), 1);
}

TEST(TestResultCache, PruneExpiredPromotedEntryAmongLiveEntries) {
  Cache cache;
  const auto now = SteadyTime{};
  ASSERT_TRUE(cache.put(key(1), inode(), now));
  ASSERT_TRUE(cache.put(key(2), inode(), now + 1_min));
  ASSERT_TRUE(cache.put(key(3), inode(), now + 2_min));
  // The oldest entry becomes MRU, then is surrounded by younger live entries.
  EXPECT_TRUE(cache.get(key(1), now + 9_min));
  EXPECT_TRUE(cache.get(key(2), now + 9_min));
  EXPECT_EQ(cache.pruneExpired(now + 10_min), 1);
  EXPECT_EQ(cache.size(), 2);
  EXPECT_TRUE(cache.get(key(2), now + 10_min));
  EXPECT_TRUE(cache.get(key(3), now + 10_min));
  EXPECT_FALSE(cache.get(key(1), now + 10_min));
  EXPECT_EQ(cache.pruneExpired(now + 12_min), 2);
  EXPECT_EQ(cache.size(), 0);
}

TEST(TestResultCache, ConcurrentAccessRemainsWithinEntryLimit) {
  constexpr size_t capacity = 4096;
  Cache cache(capacity);
  const auto now = SteadyTime{};
  std::vector<std::jthread> threads;
  for (size_t thread = 0; thread < 8; thread++) {
    threads.emplace_back([&, thread]() {
      auto value = inode();
      for (size_t i = 0; i < 200; i++) {
        auto request = key(thread + 1);
        request.requestId = Uuid::from(i + 1, thread + 1);
        EXPECT_TRUE(cache.put(request, value, now));
        EXPECT_EQ(cache.get(request, now), value);
        EXPECT_FALSE(cache.put(request, value, now + 1_s));
        if (i % 20 == 0) {
          EXPECT_LE(cache.size(), capacity);
          cache.pruneExpired(now);
        }
      }
    });
  }
  threads.clear();
  EXPECT_EQ(cache.size(), 1600);
  EXPECT_LE(cache.size(), capacity);
  EXPECT_EQ(cache.pruneExpired(now + 10_min), 1600);
}

}  // namespace hf3fs::meta::server
