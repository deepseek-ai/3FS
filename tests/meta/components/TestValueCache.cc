#include <folly/memory/Malloc.h>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/monitor/Recorder.h"
#include "fbs/meta/ValueCache.h"
#include "tests/meta/MonitorSamples.h"

namespace hf3fs::meta::server {
namespace {

using Key = ValueCache::Key;

Key inode(uint64_t id) { return Key::inode(InodeId(id)); }
Key entry(std::string_view name, uint64_t parent = 1) { return Key::entry(InodeId(parent), name); }

std::optional<std::string> valueOf(const ValueCache::Handle &entry) {
  auto value = entry->value();
  return value ? std::optional<std::string>(*value) : std::nullopt;
}

size_t chargedBytes(const Key &key,
                    std::string_view value = "v",
                    ValueCache::Eviction eviction = ValueCache::Eviction::LRU) {
  ValueCache cache(1 << 20, 1, nullptr, eviction);
  cache.put(key, 0, value);
  return cache.bytes();
}

TEST(TestValueCache, MetricsFollowEveryInsertionAndRemoval) {
  ValueCache::Metrics metrics("test.value_cache");
  using Counts = std::map<String, int64_t>;
  const auto current = [] {
    const CollectedSamples samples;
    return std::pair{samples.sum("test.value_cache.bytes"), samples.byTag("test.value_cache.entries")};
  };
  const auto zero = Counts{};
  // One shard that fits exactly two equal entries: an inode key is two bytes
  // shorter than these entry keys.
  const auto each = int64_t(chargedBytes(entry("d0")));
  ASSERT_EQ(int64_t(chargedBytes(inode(0), "vvv")), each);
  {
    ValueCache cache(2 * each, 1, &metrics);
    EXPECT_EQ(CollectedSamples().sum("test.value_cache.capacity_bytes"), 2 * each);
    {
      // Caches sharing the metrics add up their budgets.
      ValueCache other(each, 1, &metrics);
      EXPECT_EQ(CollectedSamples().sum("test.value_cache.capacity_bytes"), 3 * each);
    }
    EXPECT_EQ(CollectedSamples().sum("test.value_cache.capacity_bytes"), 2 * each);
    cache.put(inode(0), 1, "vvv");
    cache.put(entry("d1"), 1, "v");
    EXPECT_EQ(current(), std::pair(2 * each, Counts{{"dentry", 1}, {"inode", 1}}));
    // A capacity eviction, a replacement, a refused older value and an
    // oversized value all leave two entries.
    cache.put(entry("d2"), 1, "v");
    cache.put(entry("d2"), 5, "v");
    cache.put(entry("d2"), 4, "v");
    cache.put(entry("dx"), 9, std::string(4 * each, 'x'));
    EXPECT_EQ(int64_t(cache.bytes()), 2 * each);
    EXPECT_EQ(current(), std::pair(2 * each, Counts{{"dentry", 2}}));
    cache.erase(entry("d2"));
    cache.erase(entry("d2"));
    EXPECT_EQ(current(), std::pair(each, Counts{{"dentry", 1}}));
    // A cached absence is negative, whatever its key.
    cache.put(entry("d3"), 1, std::nullopt);
    EXPECT_EQ(current().second, (Counts{{"dentry", 1}, {"negative", 1}}));
    EXPECT_EQ(cache.evict(2), 2);
    EXPECT_EQ(current(), std::pair(int64_t(0), zero));
    cache.put(inode(4), 1, "v");
  }
  // A destroyed cache takes back what it held.
  EXPECT_EQ(current(), std::pair(int64_t(0), zero));
  EXPECT_EQ(CollectedSamples().sum("test.value_cache.capacity_bytes"), 0);
}

TEST(TestValueCache, KeysTellInodesParentsAndNamesApart) {
  ValueCache cache(1 << 20, 4);
  const std::string longName(200, 'n');
  const auto longOther = longName.substr(1) + "m";
  const std::vector<std::pair<Key, std::string>> keys = {
      {inode(1), "inode 1"},
      {inode(2), "inode 2"},
      {entry(""), "empty name"},
      {entry("a"), "a"},
      {entry("a", 2), "a under 2"},
      {entry(std::string(16, 'x')), "16 bytes"},
      {entry(std::string(17, 'x')), "17 bytes"},
      {entry(longName), "long"},
      {entry(longOther), "long other"},
      {entry(longName, 2), "long under 2"},
  };
  for (const auto &[key, value] : keys) cache.put(key, 1, value);
  for (const auto &[key, value] : keys) {
    auto hit = cache.get(key);
    ASSERT_TRUE(hit) << value;
    EXPECT_EQ(valueOf(hit), value);
  }
  // Each key is rebuilt from its parts: equal keys find the same entry.
  EXPECT_EQ(valueOf(cache.get(entry(std::string(200, 'n')))), "long");
  EXPECT_FALSE(cache.get(entry("b")));
  EXPECT_FALSE(cache.get(inode(3)));
}

TEST(TestValueCache, RoundTripAndAbsence) {
  ValueCache cache(1 << 20, 4);
  auto inserted = cache.put(entry("a"), 7, "alpha");
  auto absent = cache.put(entry("b"), 9, std::nullopt);

  auto a = cache.get(entry("a"));
  ASSERT_TRUE(a);
  EXPECT_EQ(a.get(), inserted.get());
  EXPECT_EQ(a->readVersion(), 7);
  EXPECT_EQ(valueOf(a), "alpha");

  // An absent value is cached too: the caller validates it like any other.
  // An empty value is not an absence.
  auto b = cache.get(entry("b"));
  ASSERT_TRUE(b);
  EXPECT_EQ(b.get(), absent.get());
  EXPECT_EQ(b->readVersion(), 9);
  EXPECT_FALSE(valueOf(b));
  EXPECT_FALSE(cache.get(entry("c")));
  EXPECT_EQ(valueOf(cache.put(entry("e"), 1, "")), "");

  cache.erase(entry("a"));
  EXPECT_FALSE(cache.get(entry("a")));
  EXPECT_EQ(valueOf(a), "alpha");
  cache.erase(entry("a"));  // idempotent
}

TEST(TestValueCache, HitsPinTheSameShortAndLongPayloads) {
  ValueCache cache(1 << 20, 1);
  const auto key = entry("key");
  for (const auto &value : {std::string("short"), std::string(8192, 'x')}) {
    auto original = cache.put(key, 7, value);
    ASSERT_TRUE(original);
    const auto *data = original->value()->data();
    for (size_t repeat = 0; repeat < 100; ++repeat) {
      auto hit = cache.get(key);
      ASSERT_TRUE(hit);
      EXPECT_EQ(hit.get(), original.get());
      EXPECT_EQ(hit->value()->data(), data);
      EXPECT_EQ(valueOf(hit), value);
    }

    auto replacement = cache.put(key, 8, "replacement");
    EXPECT_NE(replacement.get(), original.get());
    EXPECT_EQ(original->value()->data(), data);
    EXPECT_EQ(valueOf(original), value);
    // An old validation result cannot remove the replacement it never saw.
    cache.erase(key, original);
    EXPECT_EQ(cache.get(key).get(), replacement.get());
    cache.erase(key, replacement);
    EXPECT_FALSE(cache.get(key));
    EXPECT_EQ(valueOf(replacement), "replacement");
    EXPECT_EQ(valueOf(original), value);
  }

  ValueCache::Handle held;
  {
    ValueCache temporary(1 << 20, 1);
    held = temporary.put(entry("temporary"), 9, "outlives cache");
  }
  ASSERT_TRUE(held);
  EXPECT_EQ(held->readVersion(), 9);
  EXPECT_EQ(valueOf(held), "outlives cache");
}

TEST(TestValueCache, OverwriteReplacesTheValueAndItsAccounting) {
  ValueCache cache(1 << 20, 1);
  auto old = cache.put(entry("k"), 1, std::string(100, 'x'));
  const auto big = cache.bytes();
  auto replacement = cache.put(entry("k"), 2, "y");
  EXPECT_LT(cache.bytes(), big);
  auto value = cache.get(entry("k"));
  ASSERT_TRUE(value);
  EXPECT_EQ(value.get(), replacement.get());
  EXPECT_EQ(value->readVersion(), 2);
  EXPECT_EQ(valueOf(value), "y");
  EXPECT_EQ(old->readVersion(), 1);
  EXPECT_EQ(valueOf(old), std::string(100, 'x'));
}

TEST(TestValueCache, EvictsTheLeastRecentlyUsedEntryAndKeepsHeldValuesAlive) {
  const auto cost = chargedBytes(entry("a"));
  ValueCache cache(3 * cost, 1);
  cache.put(entry("a"), 1, "v");
  auto held = cache.put(entry("b"), 2, "v");
  cache.put(entry("c"), 3, "v");
  EXPECT_EQ(cache.bytes(), 3 * cost);

  // Accessing a must promote it ahead of both b and c; b is now the victim.
  EXPECT_TRUE(cache.get(entry("a")));
  cache.put(entry("d"), 4, "v");
  EXPECT_FALSE(cache.get(entry("b")));
  EXPECT_TRUE(cache.get(entry("a")));
  EXPECT_TRUE(cache.get(entry("c")));
  EXPECT_TRUE(cache.get(entry("d")));
  EXPECT_EQ(cache.bytes(), 3 * cost);
  EXPECT_EQ(held->readVersion(), 2);
  EXPECT_EQ(valueOf(held), "v");

  // Replacing a refreshes its recency too; touching d next leaves c as the
  // least recently used entry.
  cache.put(entry("a"), 5, "v");
  EXPECT_TRUE(cache.get(entry("d")));
  cache.put(entry("e"), 6, "v");
  EXPECT_FALSE(cache.get(entry("c")));
  EXPECT_TRUE(cache.get(entry("a")));
  EXPECT_TRUE(cache.get(entry("d")));
  EXPECT_TRUE(cache.get(entry("e")));
  EXPECT_EQ(cache.bytes(), 3 * cost);
}

TEST(TestValueCache, EvictRemovesBoundedBatchesAcrossShards) {
  ValueCache cache(1 << 20, 4);
  for (int i = 0; i < 10; ++i) cache.put(inode(i), 1, "v");
  auto held = cache.get(inode(0));
  EXPECT_EQ(cache.evict(4), 4);
  EXPECT_EQ(cache.evict(100), 6);
  EXPECT_EQ(cache.evict(100), 0);
  EXPECT_EQ(cache.bytes(), 0);
  for (int i = 0; i < 10; ++i) EXPECT_FALSE(cache.get(inode(i)));
  EXPECT_EQ(valueOf(held), "v");
}

TEST(TestValueCache, GrowingReplacementEvictsOtherEntriesWithinTheByteBudget) {
  const std::string small(32, 's');
  const auto smallBytes = chargedBytes(entry("k"), small);
  const std::string large(3 * smallBytes, 'l');
  const auto largeBytes = chargedBytes(entry("k"), large);
  const auto budget = largeBytes + smallBytes;
  ValueCache cache(budget, 1);
  cache.put(entry("a"), 1, small);
  auto evicted = cache.put(entry("b"), 2, small);
  auto old = cache.put(entry("k"), 3, small);
  EXPECT_TRUE(cache.get(entry("a")));

  auto grown = cache.put(entry("k"), 4, large);
  EXPECT_FALSE(cache.get(entry("b")));
  EXPECT_TRUE(cache.get(entry("a")));
  EXPECT_EQ(cache.get(entry("k")).get(), grown.get());
  EXPECT_EQ(valueOf(grown), large);
  EXPECT_EQ(cache.bytes(), budget);
  EXPECT_EQ(valueOf(old), small);
  EXPECT_EQ(valueOf(evicted), small);
}

TEST(TestValueCache, OversizedReplacementDropsTheOldEntryButReturnsTheNewValue) {
  const auto cost = chargedBytes(entry("old"));
  ValueCache cache(2 * cost, 1);
  auto old = cache.put(entry("old"), 1, "v");
  auto other = cache.put(entry("oth"), 2, "v");
  const std::string huge(4 * cost, 'z');
  auto refused = cache.put(entry("old"), 3, huge);
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->readVersion(), 3);
  EXPECT_EQ(valueOf(refused), huge);
  EXPECT_FALSE(cache.get(entry("old")));
  EXPECT_EQ(cache.get(entry("oth")).get(), other.get());
  EXPECT_EQ(cache.bytes(), cost);
  EXPECT_EQ(valueOf(old), "v");

  auto newRefused = cache.put(entry("huge"), 4, huge);
  EXPECT_EQ(valueOf(newRefused), huge);
  EXPECT_FALSE(cache.get(entry("huge")));
  EXPECT_EQ(cache.get(entry("oth")).get(), other.get());
  EXPECT_EQ(cache.bytes(), cost);

  // Too large to represent: not even an uncached entry.
  EXPECT_FALSE(cache.put(entry("max"), 5, std::string(2 << 20, 'm')));
  EXPECT_TRUE(ValueCache::make(entry("max"), 5, std::string((2 << 20) - 1, 'm')));
}

TEST(TestValueCache, DisabledCacheStillReturnsOwnedPositiveAndNegativeValues) {
  ValueCache cache(0, 4);
  auto value = cache.put(entry("value"), 7, "uncached");
  auto absent = cache.put(entry("absent"), 8, std::nullopt);
  ASSERT_TRUE(value);
  EXPECT_EQ(valueOf(value), "uncached");
  ASSERT_TRUE(absent);
  EXPECT_EQ(absent->readVersion(), 8);
  EXPECT_FALSE(valueOf(absent));
  EXPECT_FALSE(cache.get(entry("value")));
  EXPECT_FALSE(cache.get(entry("absent")));
  EXPECT_EQ(cache.bytes(), 0);
}

TEST(TestValueCache, HitKeepsAHotEntryAcrossManyColdInserts) {
  ValueCache cache(4 * chargedBytes(inode(99), "12345678"), 1);
  auto held = cache.put(inode(0), 0, "12345678");
  for (uint64_t i = 1; i < 100; ++i) {
    EXPECT_EQ(cache.get(inode(0)).get(), held.get()) << i;
    cache.put(inode(i), i, "12345678");
  }
  auto hot = cache.get(inode(0));
  ASSERT_TRUE(hot);
  EXPECT_EQ(hot->readVersion(), 0);
}

TEST(TestValueCache, ShardsAreIndependentAndConcurrentAccessIsSafe) {
  for (auto policy : {ValueCache::Eviction::LRU, ValueCache::Eviction::S3FIFO}) {
    constexpr size_t budget = 4096;
    ValueCache cache(budget, 16, nullptr, policy);
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
      threads.emplace_back([&cache, t] {
        for (int i = 0; i < 2000; ++i) {
          const auto key = entry("key-" + std::to_string(t * 1000 + i), t);
          auto held = cache.put(key, i, "v");
          if (i % 3 == 0) cache.erase(key);
          (void)cache.get(key);
          EXPECT_EQ(held->readVersion(), uint64_t(i));
          EXPECT_EQ(valueOf(held), "v");
        }
      });
    }
    for (auto &thread : threads) thread.join();
    EXPECT_LE(cache.bytes(), budget);
    EXPECT_GT(cache.evict(10000), 0);
    EXPECT_EQ(cache.bytes(), 0);
  }
}

TEST(TestValueCache, DelayedFillDoesNotReplaceANewerSnapshot) {
  ValueCache cache(1 << 20, 1);
  auto latest = cache.put(entry("key"), 20, "new");
  const auto bytes = cache.bytes();
  auto delayed = cache.put(entry("key"), 10, "old");
  EXPECT_EQ(valueOf(delayed), "old");
  EXPECT_EQ(cache.get(entry("key")), latest);
  EXPECT_EQ(cache.bytes(), bytes);
}

TEST(TestValueCache, PoliciesPreserveHandlesAcrossEviction) {
  const std::string payload(600, 'x');
  for (auto policy : {ValueCache::Eviction::LRU, ValueCache::Eviction::S3FIFO}) {
    ValueCache cache(3 * chargedBytes(inode(0), payload, policy), 1, nullptr, policy);
    auto held = cache.put(inode(1), 7, payload);
    for (uint64_t i = 2; i < 50; ++i) {
      cache.get(inode(1));
      cache.put(inode(i), i, payload);
    }
    EXPECT_EQ(valueOf(held), payload);
    EXPECT_EQ(held->readVersion(), 7);
    cache.evict(1000);
    EXPECT_EQ(cache.bytes(), 0);
    EXPECT_EQ(valueOf(held), payload);
  }
}

TEST(TestValueCache, OnlyAlgorithmsWithStateAddBytesToEntries) {
  // 32 header bytes, an 8-byte inode key and an 8-byte value fill a 48-byte
  // allocation exactly: an LRU entry, like an uncached one, takes nothing
  // more, while S3FIFO's state byte needs the next size class.
  const auto exact = folly::goodMallocSize(48);
  ASSERT_EQ(exact, 48);
  const auto lru = chargedBytes(inode(0), "12345678");
  const auto s3fifo = chargedBytes(inode(0), "12345678", ValueCache::Eviction::S3FIFO);
  EXPECT_EQ(s3fifo - lru, folly::goodMallocSize(49) - exact);
}

// String-name adapter keeps policy scenarios readable while exercising the
// same typed keys and packed entries as production.
class PolicyCache : public ValueCache {
 public:
  // S3-FIFO unless named: the default policy is LRU.
  PolicyCache(size_t capacityBytes, size_t shardCount, Eviction eviction = Eviction::S3FIFO)
      : ValueCache(capacityBytes, shardCount, nullptr, eviction) {}
  Handle put(std::string_view name, uint64_t version, std::string_view value) {
    return ValueCache::put(inode(std::hash<std::string_view>{}(name)), version, value);
  }
  Handle get(std::string_view name) { return ValueCache::get(inode(std::hash<std::string_view>{}(name))); }
  void erase(std::string_view name) { ValueCache::erase(inode(std::hash<std::string_view>{}(name))); }
};

// Ten equal entries in one shard: the small FIFO holds a tenth of the budget.
class TestS3Fifo : public ::testing::Test {
 protected:
  static constexpr size_t kEntries = 10;
  static std::string key(std::string_view prefix, size_t i) { return std::string(prefix) + std::to_string(i); }
  static void hit(PolicyCache &cache, std::string_view key, int times) {
    for (int i = 0; i < times; ++i) EXPECT_TRUE(cache.get(key)) << key;
  }
  // Distinct keys that are never read again.
  void scan(PolicyCache &cache, size_t count) {
    for (size_t i = 0; i < count; ++i) cache.put(key("cold-", next_++), 1, "v");
  }
  const size_t cost_ = chargedBytes(inode(0), "v", ValueCache::Eviction::S3FIFO);
  size_t next_ = 0;
};

TEST_F(TestS3Fifo, EntriesHitTwiceSurviveAScanThatLruDoesNot) {
  for (auto eviction : {ValueCache::Eviction::LRU, ValueCache::Eviction::S3FIFO}) {
    const auto cost = chargedBytes(inode(0), "v", eviction);
    PolicyCache cache(kEntries * cost, 1, eviction);
    for (size_t i = 0; i < 4; ++i) {
      cache.put(key("hot-", i), 1, "v");
      hit(cache, key("hot-", i), 2);
    }
    cache.put("once", 1, "v");
    hit(cache, "once", 1);
    scan(cache, 100);
    for (size_t i = 0; i < 4; ++i)
      EXPECT_EQ(bool(cache.get(key("hot-", i))), eviction == ValueCache::Eviction::S3FIFO) << i;
    EXPECT_FALSE(cache.get("once"));
    EXPECT_EQ(cache.bytes(), kEntries * cost);
  }
}

TEST_F(TestS3Fifo, AKeyReturningSoonAfterItsEvictionEntersTheMainFifo) {
  PolicyCache cache(kEntries * cost_, 1);
  cache.put("back", 1, "v");
  scan(cache, kEntries);
  EXPECT_FALSE(cache.get("back"));
  // The ghost remembers it: never hit, it still outlives the next scan.
  cache.put("back", 2, "v");
  scan(cache, 100);
  EXPECT_TRUE(cache.get("back"));

  // A key gone longer than the ghost remembers is new again.
  cache.put("late", 1, "v");
  scan(cache, kEntries);
  EXPECT_FALSE(cache.get("late"));
  scan(cache, 3 * kEntries);
  cache.put("late", 2, "v");
  scan(cache, kEntries);
  EXPECT_FALSE(cache.get("late"));
}

TEST_F(TestS3Fifo, TheMainFifoGivesHitEntriesAnotherPass) {
  // The small FIFO holds two entries, so one leaves the main FIFO alone.
  PolicyCache cache(2 * kEntries * cost_, 1);
  for (size_t i = 0; i < 2 * kEntries; ++i) {
    cache.put(key("m-", i), 1, "v");
    hit(cache, key("m-", i), 2);
  }
  // All but the newest move to the main FIFO, which then evicts its oldest
  // entry: promotion does not carry hits over.
  cache.put("x", 1, "v");
  hit(cache, "m-1", 1);
  // m-1 is now the oldest, but was hit: m-2 is evicted instead.
  cache.put("y", 1, "v");
  EXPECT_FALSE(cache.get("m-0"));
  EXPECT_FALSE(cache.get("m-2"));
  EXPECT_TRUE(cache.get("m-1"));
  EXPECT_TRUE(cache.get("x"));
  EXPECT_TRUE(cache.get("y"));
  EXPECT_EQ(cache.bytes(), 2 * kEntries * cost_);
}

TEST_F(TestS3Fifo, AHotEntryStaysInTheMainFifoAcrossReplacementAndErase) {
  PolicyCache cache(kEntries * cost_, 1);
  cache.put("hot", 1, "v");
  hit(cache, "hot", 2);
  scan(cache, kEntries);  // moves it to the main FIFO
  cache.put("hot", 2, "v");
  scan(cache, 100);
  EXPECT_EQ(cache.get("hot")->readVersion(), 2);

  cache.erase("hot");
  EXPECT_FALSE(cache.get("hot"));
  cache.put("hot", 3, "v");
  scan(cache, 100);
  EXPECT_EQ(cache.get("hot")->readVersion(), 3);

  // An entry that has not earned the main FIFO starts over.
  cache.put("warm", 1, "v");
  hit(cache, "warm", 1);
  cache.erase("warm");
  cache.put("warm", 2, "v");
  scan(cache, 100);
  EXPECT_FALSE(cache.get("warm"));
}

TEST_F(TestS3Fifo, ReplacingAnEntryKeepsItsPlaceAndHits) {
  // Hits before and after a refresh add up, as when Meta fills a newer
  // version of a hit value.
  PolicyCache cache(kEntries * cost_, 1);
  cache.put("warm", 1, "v");
  for (uint64_t version = 1; version <= 2; ++version) {
    hit(cache, "warm", 1);
    cache.put("warm", version, "v");
  }
  scan(cache, 100);
  auto warm = cache.get("warm");
  ASSERT_TRUE(warm);
  EXPECT_EQ(warm->readVersion(), 2);

  // A refresh is no access either: the oldest entry still leaves first.
  PolicyCache fifo(kEntries * cost_, 1);
  for (size_t i = 0; i < kEntries; ++i) fifo.put(key("f-", i), 1, "v");
  fifo.put(key("f-", 0), 2, "v");
  fifo.put("next", 1, "v");
  EXPECT_FALSE(fifo.get(key("f-", 0)));
  EXPECT_TRUE(fifo.get(key("f-", 1)));
  EXPECT_EQ(fifo.bytes(), kEntries * cost_);
}

TEST_F(TestS3Fifo, AGhostAdmitsItsKeyOnce) {
  // With half the budget for the small FIFO, an explicit evict reaches the
  // main FIFO while small entries remain.
  PolicyCache cache(kEntries * cost_, 1);
  cache.setS3Fifo({.smallRatio = 0.5});
  cache.put("back", 1, "v");
  scan(cache, kEntries);      // evicts back into the ghost
  cache.put("back", 2, "v");  // enters the main FIFO, consuming the ghost
  for (size_t i = 1; i <= 5; ++i) cache.erase(key("cold-", i));
  EXPECT_EQ(cache.evict(1), 1);
  EXPECT_FALSE(cache.get("back"));
  // Evicted from the main FIFO, it starts over in the small one.
  cache.put("back", 3, "v");
  scan(cache, 100);
  EXPECT_FALSE(cache.get("back"));
}

TEST_F(TestS3Fifo, LoweringTheGhostRatioDropsTheGhostBeforeTheNextInsertion) {
  PolicyCache cache(kEntries * cost_, 1);
  cache.put("back", 1, "v");
  scan(cache, kEntries);         // evicts back into the ghost
  cache.erase(key("cold-", 0));  // room for back without another eviction
  cache.setS3Fifo({.ghostRatio = 0});
  cache.put("back", 2, "v");
  scan(cache, 100);
  EXPECT_FALSE(cache.get("back"));
}

TEST_F(TestS3Fifo, OptionsApplyToLaterDecisions) {
  PolicyCache cache(kEntries * cost_, 1);
  // One hit is enough once the threshold drops.
  cache.setS3Fifo({.promoteHits = 1});
  cache.put("once", 1, "v");
  hit(cache, "once", 1);
  scan(cache, 100);
  EXPECT_TRUE(cache.get("once"));

  // Below its share of the budget, the small FIFO is spared: with six main
  // entries and four small ones, a larger share evicts from the main FIFO.
  for (auto ratio : {0.1, 0.5}) {
    PolicyCache sized(kEntries * cost_, 1);
    for (size_t i = 0; i < 6; ++i) {
      sized.put(key("h-", i), 1, "v");
      hit(sized, key("h-", i), 2);
    }
    scan(sized, kEntries);
    sized.setS3Fifo({.smallRatio = ratio});
    sized.put("new", 1, "v");
    EXPECT_EQ(bool(sized.get("h-0")), ratio < 0.5) << ratio;
    EXPECT_TRUE(sized.get("h-1")) << ratio;
  }
}

TEST_F(TestS3Fifo, EvictEmptiesTheCacheWhateverTheQueues) {
  PolicyCache cache(kEntries * cost_, 1);
  for (size_t i = 0; i < kEntries; ++i) {
    cache.put(key("e-", i), 1, "v");
    if (i % 2) hit(cache, key("e-", i), 2);
  }
  scan(cache, 3);
  EXPECT_EQ(cache.evict(4), 4);
  EXPECT_EQ(cache.evict(100), kEntries - 4);
  EXPECT_EQ(cache.evict(100), 0);
  EXPECT_EQ(cache.bytes(), 0);
}

}  // namespace
}  // namespace hf3fs::meta::server
