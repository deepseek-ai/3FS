#include <array>
#include <atomic>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "common/net/ib/CQVectorSelector.h"

namespace hf3fs::net::test {
namespace {

TEST(TestCQVectorSelector, DefaultAndProcessRandomDoNotAdvanceRoundRobin) {
  CQVectorSelector selector(7, 5);
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(selector.select(CQVectorStrategy::ZERO), 0);
    EXPECT_EQ(selector.select(CQVectorStrategy::PROCESS_RANDOM), 5);
  }
  for (int i = 0; i < 21; ++i) {
    EXPECT_EQ(selector.select(CQVectorStrategy::ROUND_ROBIN), (5 + i) % 7);
    EXPECT_EQ(selector.select(CQVectorStrategy::PROCESS_RANDOM), 5);
  }
}

TEST(TestCQVectorSelector, DeviceRangesAndSingleVector) {
  for (int n : {1, 3, 64, 127}) {
    CQVectorSelector selector(n, 126);
    for (int i = 0; i < n * 3; ++i) {
      EXPECT_EQ(selector.select(CQVectorStrategy::ROUND_ROBIN), (126 + i) % n);
      EXPECT_EQ(selector.select(CQVectorStrategy::PROCESS_RANDOM), 126 % n);
    }
  }
  for (int n : {0, -1}) {
    CQVectorSelector invalid(n, 5);
    for (auto strategy : {CQVectorStrategy::ZERO, CQVectorStrategy::ROUND_ROBIN, CQVectorStrategy::PROCESS_RANDOM}) {
      EXPECT_FALSE(invalid.select(strategy));
    }
  }
  CQVectorSelector selector(7, 5);
  EXPECT_FALSE(selector.select(static_cast<CQVectorStrategy>(99)));
}

TEST(TestCQVectorSelector, SkipZeroKeepsRotationAndRandomOffVectorZero) {
  for (uint32_t start : {0u, 5u, 6u, 13u, UINT32_MAX}) {
    CQVectorSelector selector(7, start, true);
    const int random = 1 + static_cast<int>(start % 6);
    EXPECT_EQ(selector.processRandomVector(), random);
    std::array<int, 7> counts{};
    for (int i = 0; i < 6 * 3; ++i) {
      auto vector = selector.select(CQVectorStrategy::ROUND_ROBIN);
      ASSERT_TRUE(vector);
      EXPECT_EQ(*vector, 1 + (random - 1 + i) % 6);
      ++counts[*vector];
      EXPECT_EQ(selector.select(CQVectorStrategy::PROCESS_RANDOM), random);
      EXPECT_EQ(selector.select(CQVectorStrategy::INHERIT, CQVectorStrategy::PROCESS_RANDOM), random);
    }
    EXPECT_EQ(counts[0], 0);
    for (int vector = 1; vector < 7; ++vector) {
      EXPECT_EQ(counts[vector], 3);
    }
    // ZERO asks for vector 0 explicitly.
    EXPECT_EQ(selector.select(CQVectorStrategy::ZERO), 0);
  }
}

TEST(TestCQVectorSelector, SkipZeroOnSingleOrInvalidDevice) {
  CQVectorSelector single(1, 9, true);
  EXPECT_EQ(single.processRandomVector(), 0);
  for (auto strategy : {CQVectorStrategy::ZERO, CQVectorStrategy::ROUND_ROBIN, CQVectorStrategy::PROCESS_RANDOM}) {
    EXPECT_EQ(single.select(strategy), 0);
  }
  CQVectorSelector two(2, 9, true);
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(two.select(CQVectorStrategy::ROUND_ROBIN), 1);
    EXPECT_EQ(two.select(CQVectorStrategy::PROCESS_RANDOM), 1);
  }
  for (int n : {0, -1}) {
    CQVectorSelector invalid(n, 5, true);
    for (auto strategy : {CQVectorStrategy::ZERO, CQVectorStrategy::ROUND_ROBIN, CQVectorStrategy::PROCESS_RANDOM}) {
      EXPECT_FALSE(invalid.select(strategy));
    }
  }
}

TEST(TestCQVectorSelector, CandidatesDefaultToNonZeroVectors) {
  EXPECT_EQ(CQVectorSelector::candidates(4, true), (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(CQVectorSelector::candidates(4, false), (std::vector<int>{0, 1, 2, 3}));
  EXPECT_EQ(CQVectorSelector::candidates(1, true), (std::vector<int>{0}));
  EXPECT_TRUE(CQVectorSelector::candidates(0, true).empty());
  EXPECT_TRUE(CQVectorSelector::candidates(-1, false, {0}).empty());
}

TEST(TestCQVectorSelector, ConfiguredCandidates) {
  // A configured list overrides skipZero, is sorted and deduplicated, and may include vector 0.
  EXPECT_EQ(CQVectorSelector::candidates(8, true, {5, 2, 5, 0}), (std::vector<int>{0, 2, 5}));
  EXPECT_EQ(CQVectorSelector::candidates(8, false, {7}), (std::vector<int>{7}));
  // Any vector the device does not have rejects the list.
  EXPECT_TRUE(CQVectorSelector::candidates(8, true, {1, 8}).empty());
  EXPECT_TRUE(CQVectorSelector::candidates(1, true, {1}).empty());
  EXPECT_TRUE(CQVectorSelector::candidates(8, true, {UINT32_MAX}).empty());
}

TEST(TestCQVectorSelector, ConfiguredCandidatesRestrictSelection) {
  for (uint32_t start : {0u, 1u, 2u, 7u, UINT32_MAX}) {
    CQVectorSelector selector(8, CQVectorSelector::candidates(8, true, {6, 2, 4}), start);
    const std::vector<int> expected{2, 4, 6};
    const auto randomIndex = start % expected.size();
    EXPECT_EQ(selector.processRandomVector(), expected[randomIndex]);
    for (size_t i = 0; i < expected.size() * 3; ++i) {
      EXPECT_EQ(selector.select(CQVectorStrategy::ROUND_ROBIN), expected[(randomIndex + i) % expected.size()]);
      EXPECT_EQ(selector.select(CQVectorStrategy::PROCESS_RANDOM), expected[randomIndex]);
    }
    EXPECT_EQ(selector.select(CQVectorStrategy::ZERO), 0);
  }
}

TEST(TestCQVectorSelector, EmptyCandidatesFailExplicitly) {
  CQVectorSelector selector(8, std::vector<int>{}, 3);
  EXPECT_EQ(selector.processRandomVector(), -1);
  EXPECT_FALSE(selector.select(CQVectorStrategy::ROUND_ROBIN));
  EXPECT_FALSE(selector.select(CQVectorStrategy::PROCESS_RANDOM));
  EXPECT_EQ(selector.select(CQVectorStrategy::ZERO), 0);
}

TEST(TestCQVectorSelector, OverrideAndRestoreInheritanceShareDeviceState) {
  CQVectorSelector selector(7, 5);
  EXPECT_EQ(selector.select(CQVectorStrategy::INHERIT, CQVectorStrategy::ROUND_ROBIN), 5);
  EXPECT_EQ(selector.select(CQVectorStrategy::ZERO, CQVectorStrategy::ROUND_ROBIN), 0);
  EXPECT_EQ(selector.select(CQVectorStrategy::PROCESS_RANDOM, CQVectorStrategy::ROUND_ROBIN), 5);
  EXPECT_EQ(selector.select(CQVectorStrategy::INHERIT, CQVectorStrategy::ROUND_ROBIN), 6);
  EXPECT_EQ(selector.select(CQVectorStrategy::ROUND_ROBIN, CQVectorStrategy::ZERO), 0);
  EXPECT_EQ(selector.select(CQVectorStrategy::INHERIT, CQVectorStrategy::PROCESS_RANDOM), 5);
  EXPECT_EQ(selector.select(CQVectorStrategy::INHERIT, CQVectorStrategy::ZERO), 0);
  EXPECT_FALSE(selector.select(CQVectorStrategy::INHERIT, CQVectorStrategy::INHERIT));
}

TEST(TestCQVectorSelector, ConcurrentConnectionsShareBalancedSequence) {
  constexpr int numVectors = 7;
  constexpr int numThreads = 8;
  constexpr int perThread = 700;
  CQVectorSelector selector(numVectors, 3);
  std::array<std::atomic<int>, numVectors> counts{};
  std::atomic<int> invalid{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < numThreads; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < perThread; ++i) {
        auto vector = selector.select(CQVectorStrategy::ROUND_ROBIN);
        if (!vector || *vector < 0 || *vector >= numVectors) {
          ++invalid;
        } else {
          ++counts[*vector];
        }
        if (selector.select(CQVectorStrategy::PROCESS_RANDOM) != 3) {
          ++invalid;
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  EXPECT_EQ(invalid, 0);
  for (auto &count : counts) {
    EXPECT_EQ(count, numThreads * perThread / numVectors);
  }
}

}  // namespace
}  // namespace hf3fs::net::test
