#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "fuse/DirectRead.h"
#include "fuse/FuseClients.h"

namespace hf3fs::test {
namespace {

using fuse::directReadEnd;
using fuse::DirectReadSample;
using fuse::TruncateGuard;
using fuse::WriteTicket;
using VL = meta::VersionedLength;

constexpr uint64_t kMB = 1 << 20;

meta::Inode fileWithLength(uint64_t length, uint64_t version) {
  meta::Inode inode(meta::InodeId(100), meta::InodeData{meta::File{}});
  inode.asFile().setVersionedLength(VL{length, version});
  return inode;
}

// No local write in flight when sampled.
DirectReadSample quietSample(uint64_t bound, uint64_t writes = 3) {
  return DirectReadSample{.truncateSeq = 0, .writesFinished = writes, .writesStarted = writes, .bound = bound};
}

// One local write in flight when sampled.
DirectReadSample busySample(uint64_t bound) {
  return DirectReadSample{.truncateSeq = 0, .writesFinished = 3, .writesStarted = 4, .bound = bound};
}

void withAttr(fuse::RcInode &inode, const std::function<void(fuse::RcInode::DynamicAttr &)> &f) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto attr = co_await inode.dynamicAttr.coLock();
    f(*attr);
  }());
}

bool writesQuiet(const fuse::RcInode &inode) {
  auto s = inode.directRead.sample();
  return fuse::localWritesQuiet(s, s.writesStarted);
}

TEST(TestFuseDirectRead, HolesBelowBoundReadAsZerosUpToIt) {
  // [0, 1M) and [4M, 5M) written, [1M, 4M) a hole: storage returns nothing for the hole.
  for (auto sample : {quietSample(5 * kMB), busySample(5 * kMB)}) {
    auto started = sample.writesStarted;
    EXPECT_EQ(directReadEnd(kMB, kMB, kMB, sample, started), 2 * kMB);
    // The data end of [4.5M, 6M) is the length.
    EXPECT_EQ(directReadEnd(9 * kMB / 2, 3 * kMB / 2, 5 * kMB, sample, started), 5 * kMB);
    // Within data, the reply is the storage result.
    EXPECT_EQ(directReadEnd(0, kMB, kMB, sample, started), kMB);
  }
}

TEST(TestFuseDirectRead, ShortFileReadOnDirectHandleStopsAtLength) {
  // pread(1M) of a 10K file on a FOPEN_DIRECT_IO handle returns 10K: the kernel does not trim such reads.
  EXPECT_EQ(directReadEnd(0, kMB, 10240, quietSample(10240), 3), 10240);
  EXPECT_EQ(directReadEnd(0, kMB, 10240, busySample(10240), 4), 10240);
  // A MAP_PRIVATE fault of the page [8K, 12K) of that file: 2K, the kernel zeroes the rest without shrinking i_size.
  EXPECT_EQ(directReadEnd(8192, 4096, 10240, quietSample(10240), 3), 10240);
}

TEST(TestFuseDirectRead, LocalWriteInFlightBeyondBoundIsNotReplied) {
  // A pwrite of [L, L + 1M) across two chunks is in flight, its second half landed first: the read gets internal
  // holes zeroed up to L + 1M, but only [off, L) existed.
  constexpr uint64_t L = 3 * kMB;
  EXPECT_EQ(directReadEnd(L, kMB, L + kMB, busySample(L), 4), L);
  // A write that started during the read is in flight too.
  EXPECT_EQ(directReadEnd(L, kMB, L + kMB, quietSample(L), 4), L);
  // Once acknowledged, the bound covers it.
  EXPECT_EQ(directReadEnd(L, kMB, L + kMB, busySample(L + kMB), 4), L + kMB);
}

TEST(TestFuseDirectRead, DataBeyondBoundIsRepliedWithoutLocalWrites) {
  // Another mount appended [L, L + 1M) and closed: with no local write in flight, it can only come from there.
  constexpr uint64_t L = 3 * kMB;
  EXPECT_EQ(directReadEnd(L, kMB, L + kMB, quietSample(L), 3), L + kMB);
  EXPECT_EQ(directReadEnd(0, 2 * L, L + kMB, quietSample(L), 3), L + kMB);
  // A read starting beyond the bound still reaches storage for it.
  EXPECT_EQ(directReadEnd(L + kMB / 2, kMB, L + kMB, quietSample(L), 3), L + kMB);
}

TEST(TestFuseDirectRead, ReadBeyondBoundWithoutDataIsEof) {
  EXPECT_EQ(directReadEnd(6 * kMB, kMB, 6 * kMB, quietSample(5 * kMB), 3), 6 * kMB);
  EXPECT_EQ(directReadEnd(6 * kMB, kMB, 6 * kMB, busySample(5 * kMB), 4), 6 * kMB);
  EXPECT_EQ(directReadEnd(5 * kMB, kMB, 5 * kMB, quietSample(5 * kMB), 3), 5 * kMB);
}

TEST(TestFuseDirectRead, QuietnessNeedsNoWriteAcrossTheRead) {
  EXPECT_TRUE(fuse::localWritesQuiet(quietSample(0), 3));
  EXPECT_FALSE(fuse::localWritesQuiet(quietSample(0), 4));
  EXPECT_FALSE(fuse::localWritesQuiet(busySample(0), 4));
}

TEST(TestFuseZeroFillBound, AcknowledgedEndCountsOnlyAtConfirmedVersion) {
  EXPECT_EQ(fuse::zeroFillBound(VL{100, 2}, VL{300, 2}), 300);
  EXPECT_EQ(fuse::zeroFillBound(VL{400, 2}, VL{300, 2}), 400);
  // Writes acknowledged before a truncate the mount has seen no longer count, nor do writes at an unseen version.
  EXPECT_EQ(fuse::zeroFillBound(VL{100, 3}, VL{300, 2}), 100);
  EXPECT_EQ(fuse::zeroFillBound(VL{100, 2}, VL{300, 3}), 100);
  EXPECT_EQ(fuse::joinVersionedLength(VL{300, 2}, VL{100, 3}), (VL{100, 3}));
  EXPECT_EQ(fuse::joinVersionedLength(VL{100, 3}, VL{300, 2}), (VL{100, 3}));
  EXPECT_EQ(fuse::joinVersionedLength(VL{100, 3}, VL{300, 3}), (VL{300, 3}));
}

TEST(TestFuseZeroFillBound, FailedWriteDoesNotLowerBound) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 0));
  attr.finishWrite({}, 0, 0, kMB);
  attr.finishWrite({}, 0, 4 * kMB, kMB);
  EXPECT_EQ(attr.zeroFillBound(), 5 * kMB);
  attr.finishWrite({}, 0, 2 * kMB, -1);
  // The hint is gone, so the next sync queries storage; reads of [1M, 4M) still see zeros, not EOF.
  EXPECT_FALSE(attr.hintLength);
  EXPECT_EQ(attr.ackedEnd, (VL{5 * kMB, 0}));
  EXPECT_EQ(attr.zeroFillBound(), 5 * kMB);
}

TEST(TestFuseZeroFillBound, TruncateVersionReplacesBound) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 0));
  attr.finishWrite({}, 0, 0, 5 * kMB);
  // Shrinking truncate.
  attr.update(fileWithLength(kMB, 1), attr.written, true);
  EXPECT_EQ(attr.zeroFillBound(), kMB);
  // Extending truncate.
  attr.update(fileWithLength(10 * kMB, 2), attr.written, true);
  EXPECT_EQ(attr.zeroFillBound(), 10 * kMB);
  // A stat reply sampled before the truncates arrives late.
  attr.update(fileWithLength(5 * kMB, 1));
  EXPECT_EQ(attr.zeroFillBound(), 10 * kMB);
  // A write that started before the truncate completes after it.
  attr.finishWrite({}, 1, 0, 12 * kMB);
  EXPECT_EQ(attr.zeroFillBound(), 10 * kMB);
  attr.finishWrite({}, 2, 10 * kMB, kMB);
  EXPECT_EQ(attr.zeroFillBound(), 11 * kMB);
}

TEST(TestFuseZeroFillState, UpdatesPublishBound) {
  fuse::RcInode inode(fileWithLength(4096, 1), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  EXPECT_EQ(inode.directRead.bound.load(), 4096);
  folly::coro::blockingWait(inode.update(fileWithLength(8192, 1)));
  EXPECT_EQ(inode.directRead.bound.load(), 8192);
  folly::coro::blockingWait(inode.update(fileWithLength(100, 2)));
  EXPECT_EQ(inode.directRead.bound.load(), 100);
  folly::coro::blockingWait(inode.update(fileWithLength(8192, 1)));
  EXPECT_EQ(inode.directRead.bound.load(), 100);
}

TEST(TestFuseZeroFillState, WriteFinishesAfterBoundCoversIt) {
  fuse::RcInode inode(fileWithLength(0, 0), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  auto ticket = WriteTicket::start(inode.directRead, 0);
  EXPECT_FALSE(writesQuiet(inode));
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, std::move(ticket), VL{8192, 0}, std::nullopt, 0, std::nullopt);
  });
  EXPECT_EQ(inode.directRead.bound.load(), 8192);
  EXPECT_TRUE(writesQuiet(inode));

  // A failed write keeps the bound, and is no longer in flight.
  ticket = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, std::move(ticket), std::nullopt, std::nullopt, 0, UtcClock::now());
    EXPECT_FALSE(attr.hintLength);
  });
  EXPECT_EQ(inode.directRead.bound.load(), 8192);
  EXPECT_TRUE(writesQuiet(inode));
}

TEST(TestFuseZeroFillState, DroppedBufferKeepsAcknowledgedLength) {
  // A buffered write [4M, 5M) was acknowledged; its flush fails and the buffer is dropped.
  fuse::RcInode inode(fileWithLength(kMB, 0), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  auto ticket = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, std::move(ticket), std::nullopt, VL{5 * kMB, 0}, 0, UtcClock::now());
  });
  EXPECT_EQ(inode.directRead.bound.load(), 5 * kMB);
  // A flush that fails before any data reaches storage is still a failed write once its buffer is dropped.
  withAttr(inode, [&](auto &attr) {
    attr.hintLength = VL{5 * kMB, 0};
    auto written = attr.written;
    inode.finishWriteLocked(attr, {}, WriteTicket(), std::nullopt, VL{6 * kMB, 0}, 0, std::nullopt);
    EXPECT_FALSE(attr.hintLength);
    EXPECT_EQ(attr.written, written + 1);
  });
  EXPECT_EQ(inode.directRead.bound.load(), 6 * kMB);
  EXPECT_TRUE(writesQuiet(inode));
}

TEST(TestFuseZeroFillState, ZeroLengthWriteDoesNotRaiseBound) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(1, 0));
  attr.finishWrite({}, 0, 3, 0);
  EXPECT_EQ(attr.ackedEnd, (VL{0, 0}));
  EXPECT_EQ(attr.zeroFillBound(), 1);
}

TEST(TestFuseZeroFillState, FullFlushRecordsOnlyEarlierWrites) {
  // The buffer starts before the write being copied: the earlier writes end where it starts.
  EXPECT_EQ(fuse::fullFlushAckedEnd(2, 3), 3);
  // The buffer starts with the write being copied: nothing in it is acknowledged.
  EXPECT_EQ(fuse::fullFlushAckedEnd(3, 3), 0);
  EXPECT_EQ(fuse::fullFlushAckedEnd(4, 3), 0);
}

TEST(TestFuseZeroFillState, FullBufferFlushPublishesOnlyAcknowledgedData) {
  // Buffer capacity 4 holds acknowledged [0, 2); write(2) of [2, 6) fills it, so [0, 4) is flushed while the write
  // is still being copied.
  fuse::RcInode inode(fileWithLength(0, 0), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  auto inFlight = WriteTicket::start(inode.directRead, 0);
  auto flush = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    auto acked = fuse::fullFlushAckedEnd(0, 2);
    inode.finishWriteLocked(attr, {}, std::move(flush), VL{acked, 0}, std::nullopt, 0, UtcClock::now());
    EXPECT_EQ(attr.hintLength, (VL{2, 0}));
  });
  EXPECT_EQ(inode.directRead.bound.load(), 2);
  // Storage holds [2, 4) of the write: not quiet, so a direct read stops at 2.
  EXPECT_FALSE(writesQuiet(inode));
  auto s = inode.directRead.sample();
  EXPECT_EQ(directReadEnd(0, 6, 4, s, s.writesStarted), 2);

  // The rest [4, 6) fills the buffer again and goes out: all of the write is in storage, published before the reply.
  flush = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    auto acked = fuse::fullFlushAckedEnd(4, 2);
    inode.finishWriteLocked(attr, {}, std::move(flush), VL{acked, 0}, std::nullopt, 0, UtcClock::now());
    EXPECT_EQ(attr.hintLength, (VL{2, 0}));
  });
  EXPECT_EQ(inode.directRead.bound.load(), 2);
  withAttr(inode, [&](auto &attr) {
    auto written = attr.written;
    auto mtime = attr.mtime;
    inode.finishWriteLocked(attr, {}, std::move(inFlight), VL{6, 0}, std::nullopt, 0, std::nullopt);
    EXPECT_EQ(attr.written, written + 1);
    EXPECT_EQ(attr.mtime, mtime);
  });
  EXPECT_EQ(inode.directRead.bound.load(), 6);
  EXPECT_TRUE(writesQuiet(inode));
}

TEST(TestFuseZeroFillState, PublishedWriteSurvivesSyncBeforeIt) {
  // write(2) of [0, 4) with buffer capacity 2: its last full flush records nothing, then a periodic sync that could
  // not take the buffer lock commits before the copy loop publishes the write.
  fuse::RcInode inode(fileWithLength(0, 0), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  auto inFlight = WriteTicket::start(inode.directRead, 0);
  for (auto bufferOff : {0, 2}) {
    withAttr(inode, [&](auto &attr) {
      auto acked = fuse::fullFlushAckedEnd(bufferOff, 0);
      inode.finishWriteLocked(attr, {}, WriteTicket::start(inode.directRead, 0), VL{acked, 0}, {}, 0, UtcClock::now());
    });
  }
  withAttr(inode, [&](auto &attr) {
    attr.update(fileWithLength(0, 0), attr.written);
    EXPECT_EQ(attr.hintLength, (VL{0, 0}));
    inode.finishWriteLocked(attr, {}, std::move(inFlight), VL{4, 0}, std::nullopt, 0, std::nullopt);
    // A later stat must not reset the hint: the publication is a write of its own.
    attr.update(fileWithLength(0, 0));
    EXPECT_EQ(attr.hintLength, (VL{4, 0}));
    EXPECT_LT(attr.synced, attr.written);
  });
  EXPECT_EQ(inode.directRead.bound.load(), 4);
  EXPECT_TRUE(writesQuiet(inode));
}

TEST(TestFuseZeroFillState, LaterWriteFlushSettlesEarlierTail) {
  // Buffer capacity 2. write(2) of [0, 3): [0, 2) goes out with a full buffer, the tail [2, 3) stays. Then write(2) of
  // [3, 4) fills the buffer [2, 4): only the earlier write, up to 3, is acknowledged.
  for (auto fail : {false, true}) {
    fuse::RcInode inode(fileWithLength(0, 0), 1, SteadyClock::now());
    folly::coro::blockingWait(inode.updateDynamicAttr());
    auto first = WriteTicket::start(inode.directRead, 0);
    withAttr(inode, [&](auto &attr) {
      auto acked = fuse::fullFlushAckedEnd(0, 0);
      inode.finishWriteLocked(attr, {}, WriteTicket::start(inode.directRead, 0), VL{acked, 0}, {}, 0, UtcClock::now());
    });
    first.detach();
    uint64_t pendingFinish = 1;
    EXPECT_EQ(inode.directRead.bound.load(), 0);

    auto second = WriteTicket::start(inode.directRead, 0);
    auto acked = fuse::fullFlushAckedEnd(2, 3);
    ASSERT_EQ(acked, 3);
    withAttr(inode, [&](auto &attr) {
      auto flush = WriteTicket::start(inode.directRead, 0);
      if (fail) {
        // The buffer is dropped: the earlier write was acknowledged, the second fails.
        inode.finishWriteLocked(attr, {}, std::move(flush), {}, VL{acked, 0}, pendingFinish, UtcClock::now());
        EXPECT_FALSE(attr.hintLength);
      } else {
        inode.finishWriteLocked(attr, {}, std::move(flush), VL{acked, 0}, {}, pendingFinish, UtcClock::now());
        EXPECT_EQ(attr.hintLength, (VL{3, 0}));
      }
    });
    // Before the second write is replied, the bound covers the first one only, and a read stops there.
    EXPECT_EQ(inode.directRead.bound.load(), 3);
    EXPECT_FALSE(writesQuiet(inode));
    auto s = inode.directRead.sample();
    EXPECT_EQ(directReadEnd(0, 4, 4, s, s.writesStarted), 3);
    if (fail) {
      second.finish();
      EXPECT_EQ(inode.directRead.bound.load(), 3);
    } else {
      withAttr(inode, [&](auto &attr) {
        inode.finishWriteLocked(attr, {}, std::move(second), VL{4, 0}, std::nullopt, 0, std::nullopt);
      });
      EXPECT_EQ(inode.directRead.bound.load(), 4);
    }
    EXPECT_TRUE(writesQuiet(inode));
  }
}

TEST(TestFuseZeroFillState, BufferedTailKeepsWriteInFlightUntilWrittenOut) {
  fuse::RcInode inode(fileWithLength(0, 0), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  // The head of a write went out with a full buffer, its tail stays buffered.
  auto inFlight = WriteTicket::start(inode.directRead, 0);
  auto flush = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, std::move(flush), VL{0, 0}, std::nullopt, 0, UtcClock::now());
  });
  inFlight.detach();
  uint64_t pendingFinish = 1;
  EXPECT_FALSE(writesQuiet(inode));

  // A periodic sync's flush fails and keeps the buffer: still in flight.
  flush = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, std::move(flush), std::nullopt, std::nullopt, 0, UtcClock::now());
  });
  EXPECT_FALSE(writesQuiet(inode));
  EXPECT_EQ(inode.directRead.bound.load(), 0);

  // The buffer is written out.
  flush = WriteTicket::start(inode.directRead, 0);
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, std::move(flush), VL{6, 0}, std::nullopt, pendingFinish, UtcClock::now());
  });
  EXPECT_EQ(inode.directRead.bound.load(), 6);
  EXPECT_TRUE(writesQuiet(inode));
}

TEST(TestFuseZeroFillState, WriteTicketFinishesOnEveryExit) {
  fuse::DirectReadState state;
  {
    auto ticket = WriteTicket::start(state, 7);
    EXPECT_TRUE(ticket);
    EXPECT_EQ(ticket.truncateVer(), 7);
    EXPECT_EQ(state.writesStarted.load(), 1);
    EXPECT_EQ(state.writesFinished.load(), 0);
  }
  EXPECT_EQ(state.writesFinished.load(), 1);

  auto a = WriteTicket::start(state, 1);
  auto b = std::move(a);
  EXPECT_FALSE(a);
  b = WriteTicket::start(state, 2);
  EXPECT_EQ(state.writesFinished.load(), 2);
  b.finish();
  b.finish();
  EXPECT_EQ(state.writesFinished.load(), 3);

  auto c = WriteTicket::start(state, 3);
  c.detach();
  EXPECT_FALSE(c);
  EXPECT_EQ(state.writesFinished.load(), 3);
  state.finishWrites(1);
  EXPECT_EQ(state.writesStarted.load(), state.writesFinished.load());
}

TEST(TestFuseZeroFillState, TruncateMarksDirectReadsToRetry) {
  fuse::DirectReadState state;
  auto before = state.sample();
  {
    TruncateGuard truncating(state);
    auto during = state.sample();
    EXPECT_EQ(during.truncateSeq & 1, 1);
    EXPECT_NE(during.truncateSeq, before.truncateSeq);
    truncating.end();
    truncating.end();
  }
  auto after = state.sample();
  EXPECT_EQ(after.truncateSeq, before.truncateSeq + 2);
  {
    // An exceptional exit still ends the truncate.
    TruncateGuard truncating(state);
  }
  EXPECT_EQ(state.sample().truncateSeq, before.truncateSeq + 4);
}

TEST(TestFuseAttrReply, CoversAcknowledgedWritesBeforeSync) {
  // Write 1M, then ls -l before any sync: meta still says 0.
  fuse::RcInode inode(fileWithLength(0, 0), 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, WriteTicket::start(inode.directRead, 0), VL{kMB, 0}, std::nullopt, 0, {});
  });
  EXPECT_EQ(folly::coro::blockingWait(inode.update(fileWithLength(0, 0))), kMB);
  // A failed write later does not take it back.
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, WriteTicket::start(inode.directRead, 0), std::nullopt, std::nullopt, 0, {});
  });
  EXPECT_EQ(folly::coro::blockingWait(inode.update(fileWithLength(0, 0))), kMB);
  // A longer meta length (another mount appended) wins.
  EXPECT_EQ(folly::coro::blockingWait(inode.update(fileWithLength(2 * kMB, 0))), 2 * kMB);
  // A truncate the mount observed replaces both.
  EXPECT_EQ(folly::coro::blockingWait(inode.update(fileWithLength(4096, 1))), 4096);
}

TEST(TestFuseAttrReply, CoversBufferedWritesAtConfirmedVersion) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(100, 1));
  attr.bufferedAckedEnd = VL{8192, 1};
  EXPECT_EQ(attr.zeroFillBound(), 100);
  EXPECT_EQ(attr.attrReplyLength(), 8192);
  attr.update(fileWithLength(10, 2));
  EXPECT_EQ(attr.attrReplyLength(), 10);
}

TEST(TestFuseAttrReply, SetattrReplyUpdatesBeforeReplying) {
  // chmod after a 1M write: the reply is installed unconditionally, so it must not carry meta's 0.
  auto remote = fileWithLength(0, 0);
  remote.data().mtime = UtcTime::fromSeconds(1);
  remote.data().ctime = remote.data().mtime;
  fuse::RcInode inode(remote, 1, SteadyClock::now());
  folly::coro::blockingWait(inode.updateDynamicAttr());
  auto writeTime = UtcTime::fromSeconds(5);
  withAttr(inode, [&](auto &attr) {
    inode.finishWriteLocked(attr, {}, WriteTicket::start(inode.directRead, 0), VL{kMB, 0}, std::nullopt, 0, writeTime);
  });
  auto reply = remote;
  reply.asFile().setVersionedLength(VL{0, 0});
  folly::coro::blockingWait(inode.updateForReply(reply, 1_us));
  EXPECT_EQ(reply.asFile().length, kMB);
  EXPECT_EQ(reply.mtime, writeTime);
  EXPECT_EQ(inode.directRead.bound.load(), kMB);

  // A utimens result whose meta length moved ahead, from another mount, raises the bound before the reply.
  auto utimes = fileWithLength(3 * kMB, 0);
  folly::coro::blockingWait(inode.updateForReply(utimes, 1_us, 1));
  EXPECT_EQ(utimes.asFile().length, 3 * kMB);
  EXPECT_EQ(inode.directRead.bound.load(), 3 * kMB);
  withAttr(inode, [&](auto &attr) { EXPECT_FALSE(attr.mtime); });
}

}  // namespace
}  // namespace hf3fs::test
