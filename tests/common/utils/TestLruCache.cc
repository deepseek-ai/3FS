#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <string_view>

#include "common/utils/LruCache.h"

namespace hf3fs::test {
namespace {

TEST(TestLruCache, Normal) {
  LruCache<int, int> cache(4);
  ASSERT_TRUE(cache.empty());
  ASSERT_EQ(cache.size(), 0);
  ASSERT_EQ(cache.begin(), cache.end());

  cache[1] = 1;
  cache[2] = 2;
  cache[3] = 3;
  cache[4] = 4;
  ASSERT_FALSE(cache.empty());
  ASSERT_EQ(cache.size(), 4);
  ASSERT_NE(cache.begin(), cache.end());

  auto it = cache.begin();
  ASSERT_EQ(it->second, 4);
  ++it;
  ASSERT_EQ(it->second, 3);
  ++it;
  ASSERT_EQ(it->second, 2);
  ++it;
  ASSERT_EQ(it->second, 1);
  ++it;
  ASSERT_EQ(it, cache.end());

  cache[1] = 1;
  ASSERT_EQ(cache.front().second, 1);
  ASSERT_EQ(cache.back().second, 2);

  ASSERT_TRUE(cache.emplace(5, 5).second);
  ASSERT_EQ(cache.front().second, 5);
  ASSERT_EQ(cache.back().second, 3);
  ASSERT_EQ(cache.size(), 4);

  cache.promote(cache.find(1));
  ASSERT_EQ(cache.front().second, 1);
  ASSERT_EQ(cache.back().second, 3);

  cache.obsolete(cache.find(1));
  ASSERT_EQ(cache.front().second, 5);
  ASSERT_EQ(cache.back().second, 1);

  it = cache.erase(5);
  ASSERT_EQ(it, cache.begin());
  it = cache.erase(cache.find(1));
  ASSERT_EQ(it, cache.end());

  ASSERT_EQ(cache.size(), 2);
  auto idx = 0;
  for (auto &pair : cache) {
    ASSERT_EQ(pair.first, 4 - idx++);
  }
}

TEST(TestLruCache, ManuallyRemove) {
  constexpr auto N = 4;
  constexpr auto M = 8;

  LruCache<int, int> cache(N, false);
  for (auto i = 0; i < M; ++i) {
    cache[i] = i;
  }
  ASSERT_EQ(cache.size(), M);

  cache.evictObsoletedIf([](int, int value) { return value < 2; });
  ASSERT_EQ(cache.size(), 6);
  ASSERT_EQ(cache.back().second, 2);

  cache.evictObsoleted();
  ASSERT_EQ(cache.size(), N);
  ASSERT_EQ(cache.back().second, 4);
}

TEST(TestLruCache, EmplaceReturnsValidIteratorAfterEviction) {
  // Regression test: emplace() used to return via a robin_hood map iterator
  // that may be invalidated by the erase inside evictObsoleted().
  LruCache<int, int> cache(2);
  for (auto i = 0; i < 1000; ++i) {
    auto [it, succ] = cache.emplace(i, i);
    ASSERT_TRUE(succ);
    ASSERT_EQ(it, cache.begin());
    ASSERT_EQ(it->first, i);
    ASSERT_EQ(it->second, i);
    ASSERT_LE(cache.size(), 2);
  }
  for (auto i = 0; i < 1000; ++i) {
    cache[i] = i * 2;
    ASSERT_EQ(cache.front().first, i);
    ASSERT_EQ(cache.front().second, i * 2);
  }
}

TEST(TestLruCache, StringKeysAcceptNonOwningLookups) {
  LruCache<std::string, int> cache(4);
  const std::string longKey(1024, 'x');
  cache.emplace("short", 1);
  cache.emplace(longKey, 2);
  const std::string surrounded = "[" + longKey + "]";
  const std::string_view view(surrounded.data() + 1, longKey.size());

  auto found = cache.find(view);  // not null-terminated, and not an owning key
  ASSERT_NE(found, cache.end());
  EXPECT_EQ(found->second, 2);
  EXPECT_EQ(cache.find(std::string_view("short"))->second, 1);
  EXPECT_EQ(cache.find("short")->second, 1);
  EXPECT_EQ(cache.find(std::string_view("missing")), cache.end());
  EXPECT_EQ(cache.front().first, longKey);  // find does not promote

  const auto &readOnly = cache;
  EXPECT_EQ(readOnly.find(view)->second, 2);
  EXPECT_EQ(readOnly.find(std::string_view("short"))->second, 1);
  cache.promote(cache.find(std::string_view("short")));
  cache.emplace("third", 3);
  cache.emplace("fourth", 4);
  cache.emplace("fifth", 5);
  EXPECT_EQ(cache.find(view), cache.end());
  EXPECT_NE(cache.find(std::string_view("short")), cache.end());
}

TEST(TestLruCache, ExtractRetainsTheNodeAndPayloadUntilTheCallerReleasesIt) {
  using Cache = LruCache<int, std::unique_ptr<int>>;
  Cache cache(2, false);
  Cache::list_type removed;
  auto first = cache.emplace(1, std::make_unique<int>(11)).first;
  auto second = cache.emplace(2, std::make_unique<int>(22)).first;
  auto *firstNode = &*first;
  auto *firstValue = first->second.get();

  cache.extract(first, removed);
  EXPECT_EQ(cache.size(), 1);
  EXPECT_EQ(cache.find(1), cache.end());
  EXPECT_EQ(cache.find(2), second);
  ASSERT_EQ(removed.size(), 1);
  EXPECT_EQ(&removed.front(), firstNode);
  EXPECT_EQ(removed.front().second.get(), firstValue);
  EXPECT_EQ(*removed.front().second, 11);

  // An old extracted node and a new entry can have the same key independently.
  auto replacement = cache.emplace(1, std::make_unique<int>(33)).first;
  EXPECT_NE(&*replacement, firstNode);
  EXPECT_EQ(*replacement->second, 33);
  cache.extract(second, removed);
  EXPECT_EQ(removed.size(), 2);
  EXPECT_EQ(*removed.back().second, 22);
  EXPECT_EQ(cache.find(2), cache.end());
  removed.clear();
  EXPECT_EQ(cache.size(), 1);
  EXPECT_EQ(*cache.find(1)->second, 33);
}

}  // namespace
}  // namespace hf3fs::test
