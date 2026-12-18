#include <atomic>
#include <cerrno>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/synchronization/test/Barrier.h>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "fuse/FuseClients.h"

namespace hf3fs::test {
namespace {

const auto kSteady = SteadyTime{} + std::chrono::hours(1);
const auto kAccess = UtcTime::fromMicroseconds(2000000000000000);

meta::Inode oldFile() {
  meta::Inode inode(meta::InodeId(100), meta::InodeData{meta::File{}});
  inode.atime = inode.mtime = inode.ctime = kAccess - 2_d;
  return inode;
}

fuse::FuseConfig enabledConfig() {
  fuse::FuseConfig config;
  config.meta().atime_collector().set_enable(true);
  return config;
}

TEST(TestReadAtime, BothReadPathsShareAdmissionWithoutClose) {
  auto config = enabledConfig();
  fuse::RcInode inode(oldFile(), 1, kSteady);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(4096, config, kAccess));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(4096, config, kAccess));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(4096, config, kAccess + 10_min - 1_us));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess);
  // A permanently stale metadata snapshot must not cause extra reports.
  for (auto minutes = 10; minutes < 24 * 60; minutes += 10) {
    EXPECT_FALSE(inode.recordReadAndTryReportAtime(4096, config, kAccess + 1_min * minutes));
    EXPECT_EQ(inode.readAtime.latestRead(), kAccess + 1_min * minutes);
  }
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(4096, config, kAccess + 1_d));
  auto guard = folly::coro::blockingWait(inode.dynamicAttr.coSharedLock());
  EXPECT_EQ(guard->written, 0);
}

TEST(TestReadAtime, ErrorsAndEofDoNotConsumeSample) {
  auto config = enabledConfig();
  fuse::RcInode inode(oldFile(), 1, kSteady);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(-EIO, config, kAccess));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(0, config, kAccess));
  EXPECT_FALSE(inode.readAtime.latestRead());
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(-EIO, config, kAccess + 1_d));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(0, config, kAccess + 1_d));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_d));
}

TEST(TestReadAtime, PiggybackSamplesReadsWithoutCollectorOrDirtyWrites) {
  fuse::FuseConfig config;
  fuse::RcInode inode(oldFile(), 1, kSteady);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(4096, config, kAccess));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(8192, config, kAccess + 1_s));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(8192, config, kAccess + 10_min));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess + 10_min);
  // Enabling the collector waits for the next sample, not a relatime window.
  config.meta().atime_collector().set_enable(true);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 10_min + 1_s));
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 20_min));
  auto guard = folly::coro::blockingWait(inode.dynamicAttr.coSharedLock());
  EXPECT_EQ(guard->written, 0);
}

TEST(TestReadAtime, PiggybackSnapshotDoesNotConsumeOrRegressSample) {
  auto config = enabledConfig();
  fuse::RcInode inode(oldFile(), 1, kSteady);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  const auto syncAtime = inode.readAtime.latestRead();
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 10_min));
  EXPECT_EQ(syncAtime, kAccess);
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess + 10_min);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess + 10_min);
}

TEST(TestReadAtime, ExplicitAtimeResetDoesNotResetReportDedup) {
  auto config = enabledConfig();
  fuse::RcInode inode(oldFile(), 1, kSteady);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  inode.readAtime.resetRead();
  EXPECT_FALSE(inode.readAtime.latestRead());
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_s));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess + 1_s);
}

TEST(TestReadAtime, RelatimeUsesNewestMetadataTimestamp) {
  auto config = enabledConfig();
  for (auto member : {&meta::Inode::atime, &meta::Inode::mtime, &meta::Inode::ctime}) {
    auto snapshot = oldFile();
    snapshot.*member = kAccess;
    fuse::RcInode inode(snapshot, 1, kSteady);
    EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_d - 10_min));
    EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_d));
  }
}

TEST(TestReadAtime, NewerMetadataAndOlderSnapshotsRespectBothBaselines) {
  auto config = enabledConfig();
  auto snapshot = oldFile();
  fuse::RcInode inode(snapshot, 1, kSteady);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  snapshot.atime = kAccess + 12_h;
  inode.storeInodeSnapshot(snapshot, kSteady + 1_s);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_d));
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 36_h));
  inode.storeInodeSnapshot(oldFile(), kSteady + 2_s);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 2_d));
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 60_h));
}

TEST(TestReadAtime, HotUpdatedThresholdImmediatelyChangesSamplingInterval) {
  auto config = enabledConfig();
  auto snapshot = oldFile();
  snapshot.atime = kAccess - 4_h;
  fuse::RcInode inode(snapshot, 1, kSteady);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  config.set_relatime_threshold(2_h);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 10_min));
  config.set_relatime_threshold(1_s);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 10_min + 1_s - 1_us));
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 10_min + 1_s));
  config.set_relatime_threshold(1_d);
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess + 10_min + 2_s));
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess + 10_min + 1_s);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_d + 10_min + 1_s));
}

TEST(TestReadAtime, ZeroThresholdStillRejectsSameOrOlderSamples) {
  auto config = enabledConfig();
  config.set_relatime_threshold(0_s);
  fuse::RcInode inode(oldFile(), 1, kSteady);
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess));
  EXPECT_FALSE(inode.recordReadAndTryReportAtime(1, config, kAccess - 1_s));
  EXPECT_TRUE(inode.recordReadAndTryReportAtime(1, config, kAccess + 1_us));
}

TEST(TestReadAtime, ConcurrentOrdinaryAndRingReadsReportOnce) {
  auto config = enabledConfig();
  fuse::RcInode inode(oldFile(), 1, kSteady);
  constexpr int kThreads = 16;
  folly::test::Barrier barrier(kThreads);
  std::atomic<int> reports{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      barrier.wait();
      if (inode.recordReadAndTryReportAtime(4096, config, kAccess)) {
        reports.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto &thread : threads) thread.join();
  EXPECT_EQ(reports.load(), 1);
  EXPECT_EQ(inode.readAtime.latestRead(), kAccess);
}

}  // namespace
}  // namespace hf3fs::test
