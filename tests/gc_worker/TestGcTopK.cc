#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <unordered_map>

#include "gc_worker/service/GcTopK.h"

namespace hf3fs::gc_worker::server {
namespace {

struct RootInfo {
  explicit RootInfo(uint64_t size)
      : totalSize(size),
        payload(std::make_unique<int>(1)) {}

  uint64_t totalSize;
  // Deliberately noncopyable: selecting hotspots must not copy root metadata.
  std::unique_ptr<int> payload;
};

using RootMap = std::unordered_map<std::string, RootInfo>;

bool largerRootFirst(const RootMap::value_type &left, const RootMap::value_type &right) {
  return left.second.totalSize > right.second.totalSize;
}

TEST(GcTopK, EmptyAndZeroLimit) {
  RootMap roots;
  EXPECT_TRUE(selectTopK(roots, 10, largerRootFirst).empty());
  roots.try_emplace("root", 100);
  EXPECT_TRUE(selectTopK(roots, 0, largerRootFirst).empty());
}

TEST(GcTopK, ReturnsLargestRootsInOrderWithoutCopying) {
  RootMap roots;
  for (uint64_t i = 1; i <= 100; i++) {
    roots.try_emplace(std::to_string(i), i);
  }

  const auto top = selectTopK(roots, 10, largerRootFirst);
  ASSERT_EQ(top.size(), 10u);
  for (size_t i = 0; i < top.size(); i++) {
    EXPECT_EQ(top[i]->second.totalSize, 100 - i);
    EXPECT_EQ(top[i], &*roots.find(std::to_string(100 - i)));
    EXPECT_EQ(*top[i]->second.payload, 1);
  }
  EXPECT_EQ(roots.size(), 100u);
}

TEST(GcTopK, LimitLargerThanMapAndSingleEntry) {
  RootMap roots;
  roots.try_emplace("small", 2);
  roots.try_emplace("large", 9);
  roots.try_emplace("middle", 5);

  const auto all = selectTopK(roots, 100, largerRootFirst);
  ASSERT_EQ(all.size(), 3u);
  EXPECT_EQ(all[0]->first, "large");
  EXPECT_EQ(all[1]->first, "middle");
  EXPECT_EQ(all[2]->first, "small");

  const auto one = selectTopK(roots, 1, largerRootFirst);
  ASSERT_EQ(one.size(), 1u);
  EXPECT_EQ(one[0]->first, "large");
}

TEST(GcTopK, EqualSizesDoNotDisplaceLargerRoots) {
  RootMap roots;
  roots.try_emplace("large", 20);
  roots.try_emplace("tie1", 10);
  roots.try_emplace("tie2", 10);
  roots.try_emplace("small", 1);

  const auto top = selectTopK(roots, 2, largerRootFirst);
  ASSERT_EQ(top.size(), 2u);
  EXPECT_EQ(top[0]->first, "large");
  EXPECT_EQ(top[1]->second.totalSize, 10u);
  EXPECT_EQ(top[1], &*roots.find(top[1]->first));
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
