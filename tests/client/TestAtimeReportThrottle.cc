#include <atomic>
#include <folly/synchronization/test/Barrier.h>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "fuse/AtimeReportThrottle.h"

namespace hf3fs::test {
namespace {
const auto kAccess = UtcTime::fromMicroseconds(2000000000000000);

TEST(TestAtimeReportThrottle, SampleIntervalAndDelayedBatch) {
  fuse::AtimeReportThrottle state;
  EXPECT_FALSE(state.latestRead());
  EXPECT_TRUE(state.recordRead(kAccess, 10_min));
  EXPECT_FALSE(state.recordRead(kAccess, 10_min));
  EXPECT_FALSE(state.recordRead(kAccess + 10_min - 1_us, 10_min));
  EXPECT_EQ(state.latestRead(), kAccess);
  EXPECT_TRUE(state.recordRead(kAccess + 10_min, 10_min));
  // Out-of-order batches and backward UTC steps must not regress the sample.
  EXPECT_FALSE(state.recordRead(kAccess + 1_s, 10_min));
  EXPECT_FALSE(state.recordRead(kAccess - 1_h, 10_min));
  EXPECT_FALSE(state.recordRead(kAccess + 20_min - 1_us, 10_min));
  EXPECT_TRUE(state.recordRead(kAccess + 20_min, 10_min));
  EXPECT_EQ(state.latestRead(), kAccess + 20_min);
}

TEST(TestAtimeReportThrottle, IndependentInodesAndUpdatedInterval) {
  fuse::AtimeReportThrottle first, second;
  EXPECT_TRUE(first.recordRead(kAccess, 10_min));
  EXPECT_TRUE(second.recordRead(kAccess, 10_min));
  // No reserved deadline: shorter and longer intervals apply on the next read.
  EXPECT_TRUE(first.recordRead(kAccess + 1_s, 1_s));
  EXPECT_FALSE(second.recordRead(kAccess + 1_s, 10_min));
  EXPECT_FALSE(first.recordRead(kAccess + 2_s, 10_min));
  EXPECT_TRUE(first.recordRead(kAccess + 10_min + 1_s, 10_min));
}

TEST(TestAtimeReportThrottle, ConcurrentRingsRecordOneSamplePerInterval) {
  fuse::AtimeReportThrottle throttle;
  constexpr int kThreads = 16;
  constexpr int kRounds = 100;
  folly::test::Barrier barrier(kThreads);
  std::atomic<int> reports{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      for (int round = 0; round < kRounds; ++round) {
        barrier.wait();
        if (throttle.recordRead(kAccess + 10_min * round, 10_min)) {
          reports.fetch_add(1, std::memory_order_relaxed);
        }
        barrier.wait();
      }
    });
  }
  for (auto &thread : threads) thread.join();
  EXPECT_EQ(reports.load(), kRounds);
}

TEST(TestAtimeReportThrottle, ReportClaimSurvivesDelayedSampleAndBackwardTime) {
  fuse::AtimeReportThrottle throttle;
  const auto accessedAt = UtcTime::fromMicroseconds(2000000000000000);
  EXPECT_TRUE(throttle.tryReport(accessedAt, 1_h));
  EXPECT_FALSE(throttle.tryReport(accessedAt + 10_min, 1_h));
  EXPECT_FALSE(throttle.tryReport(accessedAt - 1_h, 1_h));
  EXPECT_FALSE(throttle.tryReport(accessedAt + 1_h - 1_us, 1_h));
  EXPECT_TRUE(throttle.tryReport(accessedAt + 1_h, 1_h));
  EXPECT_FALSE(throttle.tryReport(accessedAt + 1_h, 0_s));
}

TEST(TestAtimeReportThrottle, ConcurrentDelayedSamplesClaimOneReport) {
  fuse::AtimeReportThrottle throttle;
  const auto accessedAt = UtcTime::fromMicroseconds(2000000000000000);
  constexpr int kThreads = 16;
  folly::test::Barrier barrier(kThreads);
  std::atomic<int> reports{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    // Each reader records a sample but is paused before claiming a report.
    ASSERT_TRUE(throttle.recordRead(accessedAt + 10_min * i, 10_min));
    threads.emplace_back([&, i] {
      barrier.wait();
      if (throttle.tryReport(accessedAt + 10_min * i, 1_d)) reports.fetch_add(1, std::memory_order_relaxed);
    });
  }
  for (auto &thread : threads) thread.join();
  EXPECT_EQ(reports.load(), 1);
}

TEST(TestAtimeReportThrottle, RejectedReportRestoresPreviousWindow) {
  fuse::AtimeReportThrottle state;
  ASSERT_TRUE(state.tryReport(kAccess, 1_d));
  auto rejected = state.tryReport(kAccess + 1_d, 1_d);
  ASSERT_TRUE(rejected);
  state.cancelReport(*rejected);
  // Restore the previous report, not zero: stale readers remain suppressed.
  EXPECT_FALSE(state.tryReport(kAccess + 12_h, 1_d));
  EXPECT_TRUE(state.tryReport(kAccess + 1_d + 10_min, 1_d));
}

TEST(TestAtimeReportThrottle, DelayedRejectionDoesNotUndoNewerReport) {
  fuse::AtimeReportThrottle state;
  auto rejected = state.tryReport(kAccess, 1_d);
  ASSERT_TRUE(rejected);
  ASSERT_TRUE(state.tryReport(kAccess + 1_d, 1_d));
  state.cancelReport(*rejected);
  EXPECT_FALSE(state.tryReport(kAccess + 1_d + 10_min, 1_d));
  EXPECT_TRUE(state.tryReport(kAccess + 2_d, 1_d));
}

TEST(TestAtimeReportThrottle, ResetDiscardsSampleAndAllowsImmediateRead) {
  fuse::AtimeReportThrottle state;
  ASSERT_TRUE(state.recordRead(kAccess, 10_min));
  ASSERT_TRUE(state.tryReport(kAccess, 1_d));
  const auto beforeReset = state.latestRead();
  state.resetRead();
  EXPECT_FALSE(state.latestRead());
  EXPECT_TRUE(state.recordRead(kAccess + 1_s, 10_min));
  EXPECT_EQ(state.latestRead(), kAccess + 1_s);
  EXPECT_EQ(beforeReset, kAccess);
  EXPECT_FALSE(state.tryReport(kAccess + 1_s, 1_d));
}

}  // namespace
}  // namespace hf3fs::test
