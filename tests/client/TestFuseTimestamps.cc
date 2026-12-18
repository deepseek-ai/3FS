#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>

#include "fbs/meta/Schema.h"
#include "fuse/FuseClients.h"
#include "fuse/FuseTimes.h"

// FUSE side of the file timestamp rules: write
// times and their commit, publishing, the cacheable create replies, absorbed writes and time input.
namespace hf3fs::test {
namespace {

UtcTime us(int64_t v) { return UtcTime::fromMicroseconds(v); }

meta::Inode fileWithTimes(int64_t atime, int64_t mtime, int64_t ctime) {
  meta::Inode inode(meta::InodeId(100), meta::InodeData{meta::File{}});
  inode.atime = us(atime);
  inode.mtime = us(mtime);
  inode.ctime = us(ctime);
  return inode;
}

TEST(TestFuseTimestamps, PendingWriteSelectiveRecovery) {
  struct Case {
    int64_t mtime, ctime, sample;
    Duration granularity;
    int64_t shownMtime, shownCtime;
  };
  const auto limit = std::numeric_limits<int64_t>::max();
  const Case cases[] = {
      {100, 200, 110, 1_us, 110, 200},                         // Ordinary times stay independent.
      {1000, 100, 110, 1_us, 110, 110},                        // Recover a future hint.
      {101, 100, 90, 1_us, 101, 100},                          // A one-tick lead is not recoverable.
      {1'000'123, 100, 1'000'123, 1_s, 1'000'123, 1'000'000},  // Decide before display rounding.
      {limit, limit, 90, 1_us, limit, limit},                  // No overflow at the limit.
      {limit, limit - 1, 90, 1_us, limit, limit - 1},
  };
  for (const auto &c : cases) {
    fuse::RcInode::DynamicAttr attr;
    attr.finishWrite({}, 0, 0, 4096, us(c.sample));
    auto reply = fileWithTimes(50, c.mtime, c.ctime);
    for (int i = 0; i < 3; ++i) {
      attr.mergeTimes(reply, c.granularity);
      EXPECT_EQ(reply.mtime, us(c.shownMtime));
      EXPECT_EQ(reply.ctime, us(c.shownCtime));
      EXPECT_EQ(reply.atime, us(50));
    }
  }
}

TEST(TestFuseTimestamps, WriteTimeOnlyForWritesThatMayChangeData) {
  fuse::RcInode::DynamicAttr attr;
  // The caller passes a write time for every write but a zero-byte one.
  attr.finishWrite({}, 0, 0, 0);
  EXPECT_FALSE(attr.mtime.has_value());
  EXPECT_EQ(attr.mtimeWritten, 0);
  attr.finishWrite({}, 0, 0, -1, us(1000));
  EXPECT_EQ(attr.mtime, us(1000));
  EXPECT_EQ(attr.mtimeWritten, 2);
  attr.finishWrite({}, 0, 0, 4096, us(2000));
  EXPECT_EQ(attr.mtime, us(2000));
  EXPECT_EQ(attr.written, 3);
  EXPECT_EQ(attr.mtimeWritten, 3);

  // A failed truncate that may have changed data keeps the write time it sent.
  EXPECT_FALSE(attr.finishTruncateFailure({}, false, us(3000)));
  EXPECT_EQ(attr.mtime, us(2000));
  EXPECT_TRUE(attr.finishTruncateFailure({}, true, us(3000)));
  EXPECT_EQ(attr.mtime, us(3000));
}

// A reply clears the write time its commit carried, also when a write without a time event completed
// meanwhile; a newer write time stays for the next commit.
TEST(TestFuseTimestamps, CommittedWriteTimeIsNotSentAgain) {
  auto reply = fileWithTimes(1000, 1000, 1000);
  for (auto newerTime : {std::optional<UtcTime>(), std::optional(us(1000)), std::optional(us(2000))}) {
    SCOPED_TRACE(newerTime ? newerTime->toMicroseconds() : -1);
    fuse::RcInode::DynamicAttr attr;
    attr.finishWrite({}, 0, 0, 4096, us(1000));
    auto writever = attr.written;
    auto sent = attr.mtime;
    attr.finishWrite({}, 0, 4096, 0);
    if (newerTime) {
      attr.finishWrite({}, 0, 4096, 4096, newerTime);
    }
    attr.update(reply, writever, false, sent);
    EXPECT_LT(attr.synced, attr.written);
    EXPECT_EQ(attr.mtime, newerTime);
  }
}

// After a utimens that set mtime, the absorbed writes commit without a time until meta has them; a
// later write with a time event, or a commit that reached past them, ends it.
TEST(TestFuseTimestamps, AbsorbedWritesCommitTimeNeutral) {
  auto reply = fileWithTimes(1000, 1000, 1000);
  fuse::RcInode::DynamicAttr attr;
  attr.finishWrite({}, 0, 0, 4096, us(1000));
  EXPECT_FALSE(attr.timeNeutral());
  // utimens succeeded: clear only the time event covered by its captured generation.
  attr.absorbWrites(attr.written);
  EXPECT_TRUE(attr.timeNeutral());
  // A zero-byte write has no time event and changes nothing.
  attr.finishWrite({}, 0, 4096, 0);
  EXPECT_TRUE(attr.timeNeutral());
  // A periodic sync carried the absorbed writes to meta: later commits are ordinary again.
  attr.update(reply, attr.neutralUpTo, false);
  EXPECT_FALSE(attr.timeNeutral());

  attr.neutralUpTo = attr.written + 1;
  attr.finishWrite({}, 0, 4096, 4096, us(2000));
  EXPECT_FALSE(attr.timeNeutral());

  for (bool newerWrite : {false, true}) {
    fuse::RcInode::DynamicAttr inFlight;
    inFlight.finishWrite({}, 0, 0, 4096, us(1000));
    auto absorbedUpTo = inFlight.written;
    inFlight.finishWrite({}, 0, 4096, 0);
    if (newerWrite) inFlight.finishWrite({}, 0, 4096, 4096, us(1000));
    inFlight.absorbWrites(absorbedUpTo);
    EXPECT_EQ(inFlight.mtime, newerWrite ? std::optional(us(1000)) : std::nullopt);
    EXPECT_EQ(inFlight.timeNeutral(), !newerWrite);
    EXPECT_EQ(inFlight.neutralUpTo, absorbedUpTo);
  }
}

TEST(TestFuseTimestamps, RepliesMergeUncommittedWriteTime) {
  auto remote = fileWithTimes(1000, 1000, 1000);
  fuse::RcInode inode(remote, 1, SteadyClock::now());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    uint64_t written;
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 0, 0, 4096, us(2'500'000));
      written = attr->written;
    }
    auto reply = remote;
    co_await inode.mergeLocalTimes(reply, 1_us);
    EXPECT_EQ(reply.mtime, us(2'500'000));
    EXPECT_EQ(reply.ctime, us(2'500'000));
    EXPECT_EQ(reply.atime, us(1000));
    // Shown at the kernel granularity.
    reply = remote;
    co_await inode.mergeLocalTimes(reply, 1_s);
    EXPECT_EQ(reply.mtime, us(2'000'000));

    auto newer = fileWithTimes(1000, 3'000'000, 3'000'000);
    co_await inode.mergeLocalTimes(newer, 1_us);
    EXPECT_EQ(newer.mtime, us(3'000'000));

    // Once committed the write time is gone, so a lower explicit time from another mount shows.
    co_await inode.update(fileWithTimes(1000, 2'500'000, 2'500'000), written, true);
    auto lowered = fileWithTimes(1000, 500, 4'000'000);
    co_await inode.mergeLocalTimes(lowered, 1_us);
    EXPECT_EQ(lowered.mtime, us(500));
    EXPECT_EQ(lowered.ctime, us(4'000'000));

    meta::Inode dir(meta::InodeId(101), meta::InodeData{meta::Directory{}});
    dir.mtime = us(10);
    co_await inode.mergeLocalTimes(dir, 1_us);
    EXPECT_EQ(dir.mtime, us(10));
  }());
}

// A create reply may be cached only when the request provably created the inode.
TEST(TestFuseTimestamps, OnlyProvablyNewCreateRepliesAreCached) {
  EXPECT_TRUE(fuse::createdByRequest(O_CREAT | O_EXCL | O_WRONLY, false));
  EXPECT_TRUE(fuse::createdByRequest(O_CREAT | O_TRUNC | O_WRONLY, false));
  EXPECT_FALSE(fuse::createdByRequest(O_CREAT | O_TRUNC | O_WRONLY, true));
  EXPECT_FALSE(fuse::createdByRequest(O_CREAT | O_WRONLY, false));
  EXPECT_FALSE(fuse::createdByRequest(O_CREAT | O_APPEND | O_WRONLY, false));
  // Without write access meta never truncates, so needTruncate is false for an existing file too.
  EXPECT_FALSE(fuse::createdByRequest(O_CREAT | O_TRUNC | O_RDONLY, false));
  EXPECT_TRUE(fuse::createdByRequest(O_CREAT | O_TRUNC | O_RDWR, false));
  // mknod: FUSE creates without O_EXCL.
  EXPECT_FALSE(fuse::createdByRequest(O_RDONLY, false));
}

// closeV2 strips every retryable failure down to ending the session; the mount must own each of them.
TEST(TestFuseTimestamps, FailedCloseOwnedWheneverStripped) {
  for (auto code : {RPCCode::kInvalidAddr,
                    RPCCode::kVerifyRequestFailed,
                    RPCCode::kRequestIsEmpty,
                    RPCCode::kInvalidMessageType,
                    RPCCode::kInvalidServiceID,
                    RPCCode::kInvalidServiceName,
                    StorageClientCode::kInvalidArg,
                    StorageClientCode::kBadConfig,
                    StorageClientCode::kProtocolMismatch,
                    RPCCode::kTimeout,
                    MetaCode::kBusy}) {
    Status error(code);
    EXPECT_TRUE(meta::ErrorHandling::retryable(error)) << code;
    EXPECT_TRUE(fuse::shouldOwnFailedClose(error)) << code;
  }
  // Retried by the mount although the closer does not take them.
  for (auto code : {MetaCode::kRequestCanceled, StatusCode::kInterrupted}) {
    EXPECT_TRUE(fuse::shouldOwnFailedClose(Status(code))) << code;
  }
  EXPECT_FALSE(fuse::shouldOwnFailedClose(Status(MetaCode::kNotFound)));
  EXPECT_FALSE(fuse::shouldOwnFailedClose(Status(MetaCode::kNoPermission)));
}

TEST(TestFuseTimestamps, ExplicitTimeConversion) {
  auto sec = [](int64_t s, long ns = 0) { return timespec{s, ns}; };
  EXPECT_EQ(fuse::explicitTime(sec(1, 999'999'999)), us(1'999'999));
  // Before 1970 the floor still goes down.
  EXPECT_EQ(fuse::explicitTime(sec(-1, 500'000'000)), us(-500'000));
  EXPECT_EQ(fuse::explicitTime(sec(-1, 999'999'500)), us(-2));
  // 1601-01-01 and 2300-01-01 used to overflow through int64 nanoseconds.
  EXPECT_EQ(fuse::explicitTime(sec(-11'644'473'600)), us(-11'644'473'600'000'000));
  EXPECT_EQ(fuse::explicitTime(sec(10'413'792'000)), us(10'413'792'000'000'000));
  // Saturated to the range meta accepts.
  EXPECT_EQ(fuse::explicitTime(sec(std::numeric_limits<time_t>::max())), us(int64_t(1) << 62));
  EXPECT_EQ(fuse::explicitTime(sec(std::numeric_limits<time_t>::min())), us(-(int64_t(1) << 62)));
  // A time on the UTIME_NOW sentinel takes the next lower one.
  EXPECT_EQ(fuse::explicitTime(sec(-1, 999'999'000)), us(-2));
  EXPECT_NE(fuse::explicitTime(sec(-1, 999'999'000)), SETATTR_TIME_NOW);
}

TEST(TestFuseTimestamps, ShownTimeFloorsBefore1970) {
  timespec t;
  fuse::setTime(t, us(-500'000));
  EXPECT_EQ(t.tv_sec, -1);
  EXPECT_EQ(t.tv_nsec, 500'000'000);
  fuse::setTime(t, us(-1'000'000));
  EXPECT_EQ(t.tv_sec, -1);
  EXPECT_EQ(t.tv_nsec, 0);
  fuse::setTime(t, us(1'000'001));
  EXPECT_EQ(t.tv_sec, 1);
  EXPECT_EQ(t.tv_nsec, 1000);
  // A corrupt stored time at the end of the range does not overflow.
  fuse::setTime(t, us(std::numeric_limits<int64_t>::min()));
  EXPECT_EQ(t.tv_sec, -9'223'372'036'855);
  EXPECT_EQ(t.tv_nsec, 224'192'000);
}

}  // namespace
}  // namespace hf3fs::test
