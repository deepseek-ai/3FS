#include <algorithm>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <memory>
#include <thread>
#include <vector>

#include "fuse/ReadSessionRegistry.h"

namespace hf3fs::test {
namespace {
using fuse::ReadSessionRegistry;
using meta::InodeId;

std::vector<InodeId> observed(const ReadSessionRegistry &registry) {
  auto inodes = registry.snapshot();
  std::sort(inodes.begin(), inodes.end());
  return inodes;
}
}  // namespace

TEST(TestReadSessionRegistry, HandlesRemainReportedUntilLastRelease) {
  ReadSessionRegistry registry;
  auto first = registry.pin(InodeId(1));
  auto second = registry.pin(InodeId(1));
  auto other = registry.pin(InodeId(2));
  auto virtualFile = registry.pin(InodeId::metaJson());
  EXPECT_TRUE(first);
  EXPECT_FALSE(virtualFile);
  EXPECT_EQ(observed(registry), (std::vector{InodeId(1), InodeId(2)}));

  first = {};
  EXPECT_EQ(observed(registry), (std::vector{InodeId(1), InodeId(2)}));
  second = {};
  EXPECT_EQ(observed(registry), (std::vector{InodeId(2)}));
  other = {};
  EXPECT_TRUE(observed(registry).empty());
}

TEST(TestReadSessionRegistry, PeakCountsDistinctInodesEvenBetweenReports) {
  ReadSessionRegistry registry;
  EXPECT_EQ(registry.peakInodes(), 0);
  auto first = registry.pin(InodeId(1));
  auto duplicate = registry.pin(InodeId(1));
  auto virtualFile = registry.pin(InodeId::metaJson());
  EXPECT_EQ(registry.peakInodes(), 1);
  {
    auto transient = registry.pin(InodeId(3));
    EXPECT_EQ(registry.peakInodes(), 2);
  }
  EXPECT_EQ(observed(registry), (std::vector{InodeId(1)}));
  EXPECT_EQ(registry.peakInodes(), 2);
  first = {};
  duplicate = {};
  EXPECT_TRUE(observed(registry).empty());
  EXPECT_EQ(registry.peakInodes(), 2);

  auto reopened = registry.pin(InodeId(1));
  auto second = registry.pin(InodeId(2));
  auto third = registry.pin(InodeId(3));
  EXPECT_EQ(registry.peakInodes(), 3);
}

TEST(TestReadSessionRegistry, MovingHandlesTransfersAndReleasesTheirPins) {
  ReadSessionRegistry registry;
  auto first = registry.pin(InodeId(1));
  auto second = registry.pin(InodeId(2));
  {
    auto moved = std::move(first);
    EXPECT_FALSE(first);
    EXPECT_EQ(observed(registry), (std::vector{InodeId(1), InodeId(2)}));
    second = std::move(moved);
    EXPECT_FALSE(moved);
    EXPECT_EQ(observed(registry), (std::vector{InodeId(1)}));
  }
  EXPECT_EQ(observed(registry), (std::vector{InodeId(1)}));
  second = {};
  EXPECT_TRUE(observed(registry).empty());

  // An OPEN/CREATE whose reply cannot be delivered destroys its handle without
  // receiving RELEASE. The same RAII path must remove that reference.
  {
    auto undelivered = registry.pin(InodeId(3));
    EXPECT_EQ(observed(registry), (std::vector{InodeId(3)}));
  }
  EXPECT_TRUE(observed(registry).empty());
}

TEST(TestReadSessionRegistry, HandleMayOutliveRegistryDuringShutdown) {
  ReadSessionRegistry::Pin handle;
  {
    auto registry = std::make_unique<ReadSessionRegistry>();
    handle = registry->pin(InodeId(1));
    registry.reset();
    EXPECT_TRUE(handle);
  }
  handle = {};
  EXPECT_FALSE(handle);
}

TEST(TestReadSessionRegistry, SnapshotsDoNotExtendOpenLifetimesAndReopenIsIncluded) {
  ReadSessionRegistry registry;
  auto handle = registry.pin(InodeId(1));
  auto oldSnapshot = registry.snapshot();
  handle = {};
  EXPECT_TRUE(observed(registry).empty());
  auto reopened = registry.pin(InodeId(2));
  EXPECT_EQ(oldSnapshot, (std::vector{InodeId(1)}));
  EXPECT_EQ(observed(registry), (std::vector{InodeId(2)}));
}

TEST(TestReadSessionRegistry, SnapshotsSkipInodesOpenedTooRecently) {
  ReadSessionRegistry registry;
  const auto start = SteadyClock::now();
  auto old = registry.pin(InodeId(1), start);
  auto recent = registry.pin(InodeId(2), start + std::chrono::seconds(20));
  // A later handle of an already open inode does not restart its age.
  auto again = registry.pin(InodeId(1), start + std::chrono::seconds(25));
  EXPECT_EQ(registry.openInodes(), 2);
  EXPECT_EQ(registry.snapshot(30_s, start + std::chrono::seconds(30)), (std::vector{InodeId(1)}));
  auto both = registry.snapshot(30_s, start + std::chrono::seconds(50));
  std::sort(both.begin(), both.end());
  EXPECT_EQ(both, (std::vector{InodeId(1), InodeId(2)}));
  EXPECT_EQ(registry.snapshot(0_s, start + std::chrono::seconds(25)).size(), 2);

  // Closing every handle and reopening restarts the age.
  old = {};
  again = {};
  auto reopened = registry.pin(InodeId(1), start + std::chrono::seconds(40));
  EXPECT_EQ(registry.snapshot(30_s, start + std::chrono::seconds(50)), (std::vector{InodeId(2)}));
  EXPECT_EQ(registry.snapshot(30_s, start + std::chrono::seconds(70)).size(), 2);
  // A file closed before reaching the age is never reported.
  recent = {};
  reopened = {};
  EXPECT_TRUE(registry.snapshot(30_s, start + std::chrono::seconds(100)).empty());
  EXPECT_EQ(registry.openInodes(), 0);
}

TEST(TestReadSessionRegistry, LargeSnapshotsContainEveryDistinctInodeOnce) {
  ReadSessionRegistry registry;
  std::vector<ReadSessionRegistry::Pin> handles;
  std::vector<InodeId> expected;
  constexpr size_t total = 40000;
  for (size_t i = 1; i <= total; ++i) {
    expected.emplace_back(i);
    handles.push_back(registry.pin(InodeId(i)));
    handles.push_back(registry.pin(InodeId(i)));
  }

  EXPECT_EQ(observed(registry), expected);
}

TEST(TestReadSessionRegistry, ResamplingFiltersClosedCandidatesAcrossLookupBatches) {
  ReadSessionRegistry registry;
  std::vector<ReadSessionRegistry::Pin> handles;
  std::vector<InodeId> candidates;
  std::vector<InodeId> expected;
  for (size_t i = 1; i <= 5000; ++i) {
    candidates.emplace_back(i);
    handles.push_back(registry.pin(InodeId(i)));
    if (i % 3 == 0) {
      handles.back() = {};
    } else {
      expected.emplace_back(i);
    }
  }
  auto newHandle = registry.pin(InodeId(6000));
  const auto before = UtcTime::now();
  const auto observedAt = registry.resample(candidates);
  EXPECT_GE(observedAt, before);
  EXPECT_LE(observedAt, UtcTime::now());
  EXPECT_EQ(candidates, expected);

  handles.clear();
  registry.resample(candidates);
  EXPECT_TRUE(candidates.empty());
  EXPECT_EQ(observed(registry), (std::vector{InodeId(6000)}));
}

TEST(TestReadSessionRegistry, ConcurrentHandleDestructionPreservesOtherOpenReferences) {
  ReadSessionRegistry registry;
  auto retained = registry.pin(InodeId(1));
  std::vector<std::jthread> workers;
  for (size_t i = 0; i < 4; ++i) {
    workers.emplace_back([&] {
      for (size_t j = 0; j < 1000; ++j) {
        auto first = registry.pin(InodeId(1));
        auto second = registry.pin(InodeId(2));
        auto snapshot = registry.snapshot();
        EXPECT_NE(std::find(snapshot.begin(), snapshot.end(), InodeId(1)), snapshot.end());
      }
    });
  }
  workers.clear();
  EXPECT_EQ(observed(registry), (std::vector{InodeId(1)}));
  EXPECT_EQ(registry.peakInodes(), 2);
}

}  // namespace hf3fs::test
