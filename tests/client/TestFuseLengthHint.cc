#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "fuse/FuseClients.h"

namespace hf3fs::test {
namespace {

meta::Inode fileWithLength(uint64_t length, uint64_t version) {
  meta::Inode inode(meta::InodeId(100), meta::InodeData{meta::File{}});
  inode.asFile().setVersionedLength(meta::VersionedLength{length, version});
  return inode;
}

constexpr uint64_t kChunk = 64 << 10;

meta::Layout chunkedLayout() { return meta::Layout::newEmpty(flat::ChainTableId(1), kChunk, 1); }

// What a DataSync reply acknowledges for a file with real chunks.
meta::Inode chunkedFile(uint64_t length) {
  auto inode = fileWithLength(length, 2);
  inode.asFile().layout = chunkedLayout();
  return inode;
}

// The streak after DataSyncs acknowledged these lengths in turn.
uint64_t streakAfter(std::initializer_list<meta::VersionedLength> acked, const meta::Layout &layout = chunkedLayout()) {
  fuse::SmallAppendDetector detector;
  for (auto length : acked) detector.observe(layout, length);
  return detector.streak;
}

TEST(TestFuseSmallAppendDetector, CountsAppendsThatStayInTheEofChunk) {
  // The first DataSync only gives a baseline, whatever the file already holds.
  EXPECT_EQ(streakAfter({{5 * kChunk + 100, 2}}), 0);
  EXPECT_EQ(streakAfter({{5 * kChunk + 100, 2}, {5 * kChunk + 101, 2}, {5 * kChunk + 200, 2}}), 2);
  // Filling the chunk to its last byte leaves the EOF in it; an empty file is in the first chunk.
  EXPECT_EQ(streakAfter({{0, 2}, {1, 2}, {kChunk, 2}}), 2);
  // An overwrite confirms the same length, and a small append over the chunk boundary
  // writes the inode with or without lazy EOF: neither counts, neither starts over.
  EXPECT_EQ(streakAfter({{kChunk - 9, 2}, {kChunk - 8, 2}, {kChunk - 8, 2}, {kChunk + 8, 2}, {kChunk + 9, 2}}), 2);
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {100 + kChunk, 2}}), 1);
}

TEST(TestFuseSmallAppendDetector, LargeAppendsAndTruncatesStartOver) {
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {101 + kChunk, 2}}), 0);
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {101 + kChunk, 2}, {102 + kChunk, 2}}), 1);
  // A truncate, also to a larger size, is a new version.
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {102, 3}}), 0);
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {102, 3}, {103, 3}}), 1);
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {100, 2}}), 0);
  // Meta keeps no anchor for a layout without a chunk size.
  EXPECT_EQ(streakAfter({{100, 2}, {101, 2}, {102, 2}}, meta::Layout{}), 0);
}

TEST(TestFuseSmallAppendDetector, OnlyDataSyncRepliesAreObserved) {
  for (bool timesCommitted : {false, true}) {
    SCOPED_TRACE(timesCommitted);
    fuse::RcInode::DynamicAttr attr;
    const auto sample = UtcTime::fromMicroseconds(1000);
    uint64_t length = 0;
    attr.update(chunkedFile(length));
    auto append = [&](bool dataSync) {
      attr.finishWrite({}, 2, length, 8, sample);
      length += 8;
      if (dataSync) {
        attr.updateDataSync(chunkedFile(length), attr.written, timesCommitted, sample);
      } else {
        attr.update(chunkedFile(length), attr.written, true, sample);
      }
    };
    // fsync, FLUSH and periodic sync publish the length without feeding the detector.
    append(false);
    append(false);
    EXPECT_EQ(attr.smallAppends.streak, 0);
    append(true);
    append(true);
    EXPECT_EQ(attr.smallAppends.streak, 1);
    // A full sync between two fdatasyncs does not hide the growth they confirmed.
    append(false);
    append(true);
    EXPECT_EQ(attr.smallAppends.streak, 2);
  }
}

TEST(TestFuseLengthHint, DataSyncPreservesPendingTimesUntilFullSync) {
  const auto sample = UtcTime::fromMicroseconds(1000);
  fuse::RcInode::DynamicAttr attr;
  auto remote = fileWithLength(4096, 2);
  attr.update(remote);
  attr.finishWrite({}, 2, 0, 4096, sample);
  auto generation = attr.written;
  attr.updateDataSync(remote, generation, false, sample);
  EXPECT_EQ(attr.dataSynced, generation);
  EXPECT_EQ(attr.confirmedLength, (meta::VersionedLength{4096, 2}));
  EXPECT_LT(attr.synced, generation);
  EXPECT_LT(attr.fsynced, generation);
  EXPECT_EQ(attr.mtime, sample);

  // A subsequent full fsync/flush still owes the write event, even with no new writes.
  attr.update(remote, generation, true, sample);
  EXPECT_EQ(attr.synced, generation);
  EXPECT_EQ(attr.fsynced, generation);
  EXPECT_EQ(attr.dataSynced, generation);
  EXPECT_FALSE(attr.mtime);
}

TEST(TestFuseLengthHint, DataSyncOnlyAcknowledgesCapturedGeneration) {
  for (bool timesCommitted : {false, true}) {
    fuse::RcInode::DynamicAttr attr;
    auto remote = fileWithLength(4096, 2);
    const auto sample = UtcTime::fromMicroseconds(1000);
    attr.update(remote);
    attr.finishWrite({}, 2, 0, 4096, sample);
    auto generation = attr.written;
    // Same clock sample is still a distinct time event from a later write.
    attr.finishWrite({}, 2, 4096, 4096, sample);
    attr.updateDataSync(remote, generation, timesCommitted, sample);
    EXPECT_EQ(attr.dataSynced, generation);
    EXPECT_LT(attr.dataSynced, attr.written);
    EXPECT_EQ(attr.mtime, sample);
    EXPECT_EQ(attr.hintLength, (meta::VersionedLength{8192, 2}));
    EXPECT_EQ(attr.fsynced, timesCommitted ? generation : 0);
    EXPECT_LT(attr.synced, attr.written);
  }
}

TEST(TestFuseLengthHint, DataSyncKeepsDirtyMembershipUntilTimesCommit) {
  auto remote = fileWithLength(4096, 2);
  fuse::RcInode inode(remote, 1, SteadyClock::now());
  CoroSynchronized<std::set<meta::InodeId>> dirty;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    const auto sample = UtcTime::fromMicroseconds(1000);
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 0, 4096, sample);
      attr->updateDataSync(remote, attr->written, false, sample);
    }
    (co_await dirty.coLock())->insert(remote.id);
    EXPECT_FALSE(co_await inode.clearDirtyIfClean(dirty));
    EXPECT_TRUE((co_await dirty.coSharedLock())->contains(remote.id));
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->updateDataSync(remote, attr->written, true, sample);
    }
    EXPECT_TRUE(co_await inode.clearDirtyIfClean(dirty));
    EXPECT_FALSE((co_await dirty.coSharedLock())->contains(remote.id));
  }());
}

TEST(TestFuseLengthHint, DataSyncSnapshotKeepsObservedLengthAndHonorsTruncate) {
  for (bool timesCommitted : {false, true}) {
    auto observed = fileWithLength(4096, 2);
    const auto issuedAt = SteadyClock::now();
    fuse::RcInode inode(observed, 1, issuedAt);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      const auto sample = UtcTime::fromMicroseconds(1000);
      uint64_t generation;
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 2, 0, 128, sample);
        generation = attr->written;
      }
      // Another writer's length was already returned by stat. This client's
      // lower DataSync acknowledgement must not shrink the published snapshot.
      auto reply = fileWithLength(128, 2);
      (co_await inode.dynamicAttr.coLock())->updateDataSync(reply, generation, timesCommitted, sample);
      co_await inode.mergeConfirmedStat(reply);
      inode.storeInodeSnapshot(reply, issuedAt + 1_ms);
      EXPECT_EQ(inode.inode.load()->inode.asFile().length, 4096);
      EXPECT_EQ(co_await inode.knownLength(), 4096);

      // A genuinely newer truncate version is allowed to shrink, including to zero.
      auto truncated = fileWithLength(0, 3);
      co_await inode.update(truncated, generation, true);
      co_await inode.mergeConfirmedStat(truncated);
      inode.storeInodeSnapshot(truncated, issuedAt + 2_ms);
      EXPECT_EQ(inode.inode.load()->inode.asFile().getVersionedLength(), (meta::VersionedLength{0, 3}));
      EXPECT_EQ(co_await inode.knownLength(), 0);
    }());
  }
}

TEST(TestFuseLengthHint, CleanupCloseKeepsConfirmedLengthAndLaterWriteDirty) {
  const auto issuedAt = SteadyClock::now();
  auto observed = fileWithLength(4096, 2);
  fuse::RcInode inode(observed, 1, issuedAt);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    // This close captured no uncommitted writes. Another local write can finish
    // while its session-only metadata acknowledgement is in flight.
    const auto sample = UtcTime::fromMicroseconds(1000);
    {
      auto attrs = co_await inode.dynamicAttr.coLock();
      attrs->finishWrite({}, 2, 4096, 32, sample);
    }
    auto cleanup = fileWithLength(128, 2);
    co_await inode.update(cleanup, 0, false);
    co_await inode.mergeConfirmedStat(cleanup);
    inode.storeInodeSnapshot(cleanup, issuedAt + 1_ms);
    EXPECT_EQ(inode.inode.load()->inode.asFile().length, 4096);
    EXPECT_EQ(co_await inode.knownLength(), 4128);
    auto attrs = co_await inode.dynamicAttr.coSharedLock();
    EXPECT_LT(attrs->synced, attrs->written);
    EXPECT_LT(attrs->fsynced, attrs->written);
    EXPECT_EQ(attrs->mtime, sample);
    EXPECT_EQ(attrs->hintLength, (meta::VersionedLength{4128, 2}));
  }());
}

TEST(TestFuseLengthHint, AcknowledgedTimesDoNotDropBufferedOrConcurrentWrites) {
  auto remote = fileWithLength(4096, 2);
  fuse::RcInode inode(remote, 1, SteadyClock::now());
  CoroSynchronized<std::set<meta::InodeId>> dirty;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    const auto sample = UtcTime::fromMicroseconds(1000);
    uint64_t generation;
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 0, 4096, sample);
      generation = attr->written;
      attr->updateDataSync(remote, generation, true, sample);
    }
    (co_await dirty.coLock())->insert(remote.id);
    inode.writeBuf = std::make_shared<fuse::InodeWriteBuf>();
    inode.writeBuf->len = 32;
    EXPECT_FALSE(co_await inode.clearDirtyIfClean(dirty));
    EXPECT_TRUE((co_await dirty.coSharedLock())->contains(remote.id));
    inode.writeBuf->len = 0;
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 4096, 32, sample);
      attr->updateDataSync(remote, generation, true, sample);
    }
    EXPECT_FALSE(co_await inode.clearDirtyIfClean(dirty));
    EXPECT_TRUE((co_await dirty.coSharedLock())->contains(remote.id));
    EXPECT_EQ((co_await inode.dynamicAttr.coSharedLock())->mtime, sample);
  }());
}

TEST(TestFuseLengthHint, TruncateThenWriteAndRepeatedSync) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 0));
  attr.finishWrite({}, 0, 0, 8192);
  attr.update(fileWithLength(1024, 1), attr.written, true);
  ASSERT_EQ(attr.hintLength, (meta::VersionedLength{0, 1}));

  attr.finishWrite({}, attr.confirmedLength.truncateVer, 1024, 4096);
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{5120, 1}));
  attr.update(fileWithLength(5120, 1), attr.written);
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{0, 1}));
  EXPECT_LT(attr.fsynced, attr.written);

  // fsync/flush after a periodic sync can still pass the empty current-version hint.
  attr.update(fileWithLength(5120, 1), attr.written, true);
  attr.finishWrite({}, attr.confirmedLength.truncateVer, 5120, 1024);
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{6144, 1}));
}

TEST(TestFuseLengthHint, WriterGroupSurvivesWriteAndTruncateFailure) {
  for (auto uid : {0u, 1001u}) {
    fuse::RcInode::DynamicAttr attr;
    flat::UserInfo user(flat::Uid(uid), flat::Gid(2002));
    attr.finishWrite(user, 1, 0, 4096);
    EXPECT_EQ(attr.writer, user.uid);
    EXPECT_EQ(attr.writerGid, user.gid);

    user.gid = flat::Gid(3003);
    EXPECT_FALSE(attr.finishTruncateFailure(user, false, UtcClock::now()));
    EXPECT_EQ(attr.writerGid, flat::Gid(2002));
    EXPECT_TRUE(attr.finishTruncateFailure(user, true, UtcClock::now()));
    EXPECT_EQ(attr.writer, user.uid);
    EXPECT_EQ(attr.writerGid, user.gid);
  }
}

TEST(TestFuseLengthHint, DelayedSnapshotCannotRegressTruncateVersion) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(1024, 3));
  attr.update(fileWithLength(8192, 1));
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{0, 3}));
  attr.finishWrite({}, attr.confirmedLength.truncateVer, 1024, 1024);
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{2048, 3}));
}

TEST(TestFuseLengthHint, SyncDoesNotDiscardConcurrentWrites) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 2));
  attr.finishWrite({}, 2, 0, 1024);
  auto syncing = attr.written;
  attr.finishWrite({}, 2, 1024, 1024);
  attr.update(fileWithLength(1024, 2), syncing, true);
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{2048, 2}));
  EXPECT_LT(attr.synced, attr.written);
  EXPECT_LT(attr.fsynced, attr.written);
}

TEST(TestFuseMtime, MergeUsesConfiguredGranularityBeforeAndAfterSync) {
  for (auto granularity : {1_s, 1_ms, 1_us}) {
    auto remote = fileWithLength(1024, 2);
    auto localMtime = UtcTime::fromMicroseconds(2'123'456);
    auto roundedMtime = localMtime.castGranularity(granularity);
    remote.data().mtime = UtcTime::fromSeconds(1);
    remote.data().ctime = remote.data().mtime;
    fuse::RcInode inode(remote, 1, SteadyClock::now());
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      uint64_t written;
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 2, 0, 1024);
        attr->mtime = localMtime;
        written = attr->written;
      }
      auto stat = remote;
      EXPECT_TRUE(co_await inode.mergeStat(stat, granularity));
      EXPECT_EQ(stat.data().mtime, roundedMtime);
      EXPECT_EQ(stat.data().ctime, roundedMtime);

      // A newer remote timestamp must survive the local merge unchanged.
      auto newer = remote;
      newer.data().mtime = newer.data().ctime = UtcTime::fromSeconds(3);
      EXPECT_TRUE(co_await inode.mergeStat(newer, granularity));
      EXPECT_EQ(newer.data().mtime, UtcTime::fromSeconds(3));
      EXPECT_EQ(newer.data().ctime, UtcTime::fromSeconds(3));

      remote.data().mtime = roundedMtime;
      co_await inode.update(remote, written);
      EXPECT_FALSE((co_await inode.dynamicAttr.coSharedLock())->mtime.has_value());
      auto synced = remote;
      EXPECT_TRUE(co_await inode.mergeStat(synced, granularity));
      EXPECT_EQ(synced.data().mtime, stat.data().mtime);
    }());
  }
}

TEST(TestFuseMtime, SyncAllowsEarlierRemoteMtime) {
  for (bool fsync : {false, true}) {
    SCOPED_TRACE(fsync);
    auto remote = fileWithLength(1024, 2);
    auto localMtime = UtcTime::fromMicroseconds(2000);
    auto remoteMtime = UtcTime::fromMicroseconds(1000);
    remote.data().mtime = localMtime;
    remote.data().ctime = localMtime;
    fuse::RcInode inode(remote, 1, SteadyClock::now());
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      uint64_t syncing;
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 2, 0, 1024);
        attr->mtime = localMtime;
        syncing = attr->written;
      }
      co_await inode.update(remote, syncing, fsync);
      EXPECT_FALSE((co_await inode.dynamicAttr.coSharedLock())->mtime.has_value());

      // Another mount sets mtime backwards after our write has been synced.
      remote.data().mtime = remoteMtime;
      auto stat = remote;
      co_await inode.update(stat);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.data().mtime, remoteMtime);
      EXPECT_EQ(stat.data().ctime, remote.data().ctime);
    }());
  }
}

TEST(TestFuseMtime, SyncPreservesConcurrentWriteMtimeUntilNextSync) {
  for (bool fsync : {false, true}) {
    SCOPED_TRACE(fsync);
    auto remote = fileWithLength(1024, 2);
    auto syncedMtime = UtcTime::fromMicroseconds(1000);
    auto newMtime = UtcTime::fromMicroseconds(2000);
    remote.data().mtime = syncedMtime;
    remote.data().ctime = syncedMtime;
    fuse::RcInode inode(remote, 1, SteadyClock::now());
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      uint64_t syncing, written;
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 2, 0, 1024);
        attr->mtime = syncedMtime;
        syncing = attr->written;
        // A second write completes while the first generation is syncing.
        attr->finishWrite({}, 2, 0, 1024);
        attr->mtime = newMtime;
        written = attr->written;
      }
      co_await inode.update(remote, syncing, fsync);
      EXPECT_EQ((co_await inode.dynamicAttr.coSharedLock())->mtime, newMtime);
      auto stat = remote;
      co_await inode.update(stat);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.data().mtime, newMtime);
      EXPECT_EQ(stat.data().ctime, newMtime);

      remote.data().mtime = newMtime;
      remote.data().ctime = newMtime;
      co_await inode.update(remote, written, fsync);
      EXPECT_FALSE((co_await inode.dynamicAttr.coSharedLock())->mtime.has_value());
      remote.data().mtime = syncedMtime;
      stat = remote;
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.data().mtime, syncedMtime);
    }());
  }
}

TEST(TestFuseLengthHint, UncertainMutationRequiresFreshSync) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 2));
  attr.finishWrite({}, 2, 0, 8192);
  auto syncing = attr.written;
  // A partial write or failed truncate can change storage without a known length.
  attr.finishWrite({}, 2, 0, -1);
  attr.update(fileWithLength(8192, 2), syncing, true);
  EXPECT_FALSE(attr.hintLength);
  EXPECT_LT(attr.synced, attr.written);
  attr.finishWrite({}, 2, 0, 1024);
  EXPECT_FALSE(attr.hintLength);

  // Only a sync covering the uncertain mutation may reestablish a usable hint.
  attr.update(fileWithLength(1024, 3), attr.written, true);
  EXPECT_EQ(attr.hintLength, (meta::VersionedLength{0, 3}));
}

TEST(TestFuseLengthHint, OldVersionWriteCannotProveLengthAfterTruncate) {
  auto inode = fileWithLength(1024, 3);
  fuse::RcInode rc(inode, 1, SteadyClock::now());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await rc.updateDynamicAttr();
    {
      auto attr = co_await rc.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 0, 8192);
    }
    EXPECT_EQ(co_await rc.knownLength(), 1024);
    auto stat = inode;
    EXPECT_FALSE(co_await rc.mergeStat(stat, 1_us));
    EXPECT_EQ(stat.asFile().length, 1024);
  }());
}

TEST(TestFuseLengthHint, OrdinaryOpenDoesNotHideInFlightSyncLength) {
  for (bool openFirst : {false, true}) {
    SCOPED_TRACE(openFirst);
    auto initial = fileWithLength(0, 3);
    auto start = SteadyClock::now();
    fuse::RcInode inode(initial, 1, start);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 3, 4096, 4096);
      }
      EXPECT_EQ(co_await inode.knownLength(), 8192);
      auto syncIssued = start + 1_ms;
      auto openIssued = start + 2_ms;
      // Open starts after sync but sees the old inode before sync commits.
      // Its reply must be harmless whichever RPC completes first.
      if (openFirst) {
        co_await inode.updateOnOpen(initial, openIssued, 1, false);
      }
      auto synced = fileWithLength(8192, 3);
      co_await inode.update(synced, 1, true);
      inode.storeInodeSnapshot(synced, syncIssued);
      if (!openFirst) {
        co_await inode.updateOnOpen(initial, openIssued, 1, false);
      }
      EXPECT_EQ(co_await inode.knownLength(), 8192);
      EXPECT_EQ(inode.inode.load()->inode.asFile().length, 8192);
    }());
  }
}

TEST(TestFuseLengthHint, TruncatingOpenPublishesNewVersionBeforeOlderSync) {
  auto initial = fileWithLength(8192, 3);
  auto start = SteadyClock::now();
  fuse::RcInode inode(initial, 1, start);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 3, 0, 8192);
    }
    auto truncated = fileWithLength(1024, 4);
    co_await inode.updateOnOpen(truncated, start + 2_ms, 1, true);
    EXPECT_EQ(co_await inode.getTruncateVer(), 4);
    EXPECT_EQ(co_await inode.knownLength(), 1024);
    {
      auto attr = co_await inode.dynamicAttr.coSharedLock();
      EXPECT_EQ(attr->fsynced, attr->written);
      EXPECT_EQ(attr->hintLength, (meta::VersionedLength{0, 4}));
    }
    co_await inode.update(initial, 1, true);
    inode.storeInodeSnapshot(initial, start + 1_ms);
    EXPECT_EQ(co_await inode.knownLength(), 1024);
  }());
}

TEST(TestFuseLengthHint, OlderIssuedTruncatingOpenKeepsConfirmedLength) {
  for (bool syncReplyFirst : {false, true}) {
    SCOPED_TRACE(syncReplyFirst);
    auto start = SteadyClock::now();
    fuse::RcInode inode(fileWithLength(0, 3), 1, start);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      // O_TRUNC starts before this write, but its final query sees the data.
      auto openIssued = start + 1_ms;
      auto syncIssued = start + 2_ms;
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 3, 4096, 4096);
      }
      auto synced = fileWithLength(8192, 3);
      auto truncated = fileWithLength(8192, 4);
      if (!syncReplyFirst) {
        co_await inode.updateOnOpen(truncated, openIssued, 0, true);
        EXPECT_EQ(co_await inode.knownLength(), 8192);
      }
      co_await inode.update(synced, 1);
      inode.storeInodeSnapshot(synced, syncIssued);
      if (syncReplyFirst) {
        co_await inode.updateOnOpen(truncated, openIssued, 0, true);
      }
      // Full snapshots still follow RPC issue time, while confirmed length
      // follows truncate version even after sync clears the local write hint.
      EXPECT_EQ(inode.inode.load()->inode.asFile().getVersionedLength(), (meta::VersionedLength{8192, 3}));
      EXPECT_EQ(co_await inode.getTruncateVer(), 4);
      EXPECT_EQ(co_await inode.knownLength(), 8192);
      auto attr = co_await inode.dynamicAttr.coSharedLock();
      EXPECT_EQ(attr->hintLength, (meta::VersionedLength{0, 4}));
    }());
  }
}

TEST(TestFuseLengthHint, ConfirmedLengthShrinksWithNewVersionDespiteStaleSnapshots) {
  for (auto length : {1024u, 0u}) {
    SCOPED_TRACE(length);
    auto initial = fileWithLength(8192, 3);
    auto start = SteadyClock::now();
    fuse::RcInode inode(initial, 1, start);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      inode.storeInodeSnapshot(initial, start + 2_ms);
      co_await inode.updateOnOpen(fileWithLength(length, 4), start + 1_ms, 0, true);
      EXPECT_EQ(co_await inode.knownLength(), length);

      // A delayed pre-truncate reply must not resurrect the old larger length.
      co_await inode.update(initial);
      inode.storeInodeSnapshot(initial, start + 3_ms);
      EXPECT_EQ(co_await inode.knownLength(), length);

      // Replies from the same version may also arrive out of order.
      auto shorter = fileWithLength(length / 2, 4);
      co_await inode.update(shorter);
      inode.storeInodeSnapshot(shorter, start + 4_ms);
      EXPECT_EQ(co_await inode.knownLength(), length);

      // A newer snapshot also invalidates previously confirmed lengths before
      // its dynamic attributes have been updated.
      inode.storeInodeSnapshot(fileWithLength(512, 5), start + 5_ms);
      EXPECT_EQ(co_await inode.knownLength(), 512);
    }());
  }
}

TEST(TestFuseLengthHint, MergeStatKeepsConfirmedLengthWithDirtyWrites) {
  for (auto snapshot : {meta::VersionedLength{8192, 3}, meta::VersionedLength{4096, 4}}) {
    SCOPED_TRACE(snapshot.truncateVer);
    auto start = SteadyClock::now();
    fuse::RcInode inode(fileWithLength(8192, 3), 1, start);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      co_await inode.updateOnOpen(fileWithLength(8192, 4), start + 2_ms, 0, true);
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 4, 0, 4096);
      }
      auto stat = fileWithLength(snapshot.length, snapshot.truncateVer);
      // getattr publishes the delayed stat before merging local attributes.
      co_await inode.update(stat);
      inode.storeInodeSnapshot(stat, start + 1_ms);
      EXPECT_EQ(co_await inode.knownLength(), 8192);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.asFile().getVersionedLength(), (meta::VersionedLength{8192, 4}));
    }());
  }
}

TEST(TestFuseLengthHint, CleanMergeStatStillUsesNewestConfirmedLength) {
  for (auto length : {8192u, 1024u, 0u}) {
    SCOPED_TRACE(length);
    auto start = SteadyClock::now();
    auto initial = fileWithLength(16384, 3);
    fuse::RcInode inode(initial, 1, start);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      co_await inode.updateOnOpen(fileWithLength(length, 4), start + 2_ms, 0, true);
      auto stat = initial;
      co_await inode.update(stat);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.asFile().getVersionedLength(), (meta::VersionedLength{length, 4}));

      stat = fileWithLength(length / 2, 4);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.asFile().getVersionedLength(), (meta::VersionedLength{length, 4}));

      // A newer server version must discard our older confirmed length.
      stat = fileWithLength(0, 5);
      co_await inode.update(stat);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.asFile().getVersionedLength(), (meta::VersionedLength{0, 5}));
    }());
  }
}

TEST(TestFuseLengthHint, ConfirmedLengthDoesNotCoverUncertainDirtyWrites) {
  auto initial = fileWithLength(8192, 4);
  fuse::RcInode inode(initial, 1, SteadyClock::now());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 4, 0, -1);
    }
    auto stat = fileWithLength(4096, 4);
    co_await inode.update(stat);
    EXPECT_FALSE(co_await inode.mergeStat(stat, 1_us));
    EXPECT_EQ(stat.asFile().length, 4096);
  }());
}

TEST(TestFuseLengthHint, StatSyncReplyKeepsNewerConfirmedMetadata) {
  for (auto confirmed :
       {meta::VersionedLength{16384, 3}, meta::VersionedLength{1024, 4}, meta::VersionedLength{0, 4}}) {
    SCOPED_TRACE(confirmed.length);
    auto initial = fileWithLength(0, 3);
    fuse::RcInode inode(initial, 1, SteadyClock::now());
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        attr->finishWrite({}, 3, 0, 8192);
      }
      // A later sync or truncate finishes before the stat's earlier sync reply
      // is processed. The completed stat must retain that confirmed version.
      co_await inode.update(fileWithLength(confirmed.length, confirmed.truncateVer), 1, true);
      auto reply = fileWithLength(8192, 3);
      co_await inode.update(reply, 1);
      co_await inode.mergeConfirmedStat(reply);
      EXPECT_EQ(reply.asFile().getVersionedLength(), confirmed);
      auto attr = co_await inode.dynamicAttr.coSharedLock();
      EXPECT_EQ(attr->written, 1);
      EXPECT_EQ(attr->synced, 1);
    }());
  }
}

TEST(TestFuseLengthHint, StatSyncReplyDoesNotChaseConcurrentWrites) {
  for (auto writeVersion : {3u, 4u}) {
    SCOPED_TRACE(writeVersion);
    auto initial = fileWithLength(0, 4);
    fuse::RcInode inode(initial, 1, SteadyClock::now());
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await inode.updateDynamicAttr();
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        // This write began before a successful truncate advanced the version.
        attr->finishWrite({}, 3, 0, 8192);
      }
      auto stat = initial;
      EXPECT_FALSE(co_await inode.mergeStat(stat, 1_us));
      auto syncing = (co_await inode.dynamicAttr.coSharedLock())->written;
      {
        auto attr = co_await inode.dynamicAttr.coLock();
        // The storage query has seen 8192 bytes, then another write completes
        // before its reply arrives. Both writes succeed.
        attr->finishWrite({}, writeVersion, 8192, 8192);
      }
      auto reply = fileWithLength(8192, 4);
      co_await inode.update(reply, syncing);
      auto merged = reply;
      EXPECT_EQ(co_await inode.mergeStat(merged, 1_us), writeVersion == 4);

      // Completion accepts the confirmed snapshot without another sync, even
      // when the new old-version write still requires a future length query.
      co_await inode.mergeConfirmedStat(reply);
      EXPECT_EQ(reply.asFile().getVersionedLength(), (meta::VersionedLength{8192, 4}));
      auto attr = co_await inode.dynamicAttr.coSharedLock();
      EXPECT_EQ(attr->synced, syncing);
      EXPECT_EQ(attr->written, syncing + 1);
      EXPECT_EQ(attr->hintLength, (meta::VersionedLength{16384, writeVersion}));
    }());
  }
}

TEST(TestFuseLengthHint, LateOldVersionWriteRequiresSyncUntilMetadataCoversIt) {
  auto initial = fileWithLength(0, 3);
  fuse::RcInode inode(initial, 1, SteadyClock::now());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 3, 0, 4096);
    }
    EXPECT_EQ(co_await inode.knownLength(), 4096);
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 0, 8192);
      EXPECT_EQ(attr->hintLength, (meta::VersionedLength{8192, 2}));
    }
    auto stat = initial;
    EXPECT_FALSE(co_await inode.mergeStat(stat, 1_us));
    EXPECT_EQ(stat.asFile().length, 0);

    // A real length query can establish the length in the current version.
    auto synced = fileWithLength(4096, 3);
    co_await inode.update(synced, 2, true);
    inode.storeInodeSnapshot(synced, SteadyClock::now());
    EXPECT_EQ(co_await inode.knownLength(), 4096);
    EXPECT_TRUE(co_await inode.mergeStat(synced, 1_us));
  }());
}

TEST(TestFuseLengthHint, StaleHintCoveredByConfirmedLengthNeedsNoSync) {
  auto initial = fileWithLength(8192, 3);
  fuse::RcInode inode(initial, 1, SteadyClock::now());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 0, 8192);
    }
    for (auto length : {8191u, 8192u, 12288u}) {
      auto stat = fileWithLength(length, 3);
      EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
      EXPECT_EQ(stat.asFile().getVersionedLength(), (meta::VersionedLength{std::max(length, 8192u), 3}));
    }
  }());
}

TEST(TestFuseLengthHint, EqualLengthCurrentVersionWriteRestoresUsableHint) {
  auto initial = fileWithLength(0, 3);
  fuse::RcInode inode(initial, 1, SteadyClock::now());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await inode.updateDynamicAttr();
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 2, 0, 8192);
    }
    auto stat = initial;
    EXPECT_FALSE(co_await inode.mergeStat(stat, 1_us));
    {
      auto attr = co_await inode.dynamicAttr.coLock();
      attr->finishWrite({}, 3, 0, 8192);
      EXPECT_EQ(attr->hintLength, (meta::VersionedLength{8192, 3}));
    }
    EXPECT_TRUE(co_await inode.mergeStat(stat, 1_us));
    EXPECT_EQ(stat.asFile().length, 8192);
    EXPECT_EQ(co_await inode.knownLength(), 8192);
  }());
}

TEST(TestFuseLengthHint, RejectedTruncatePreservesDirtyAttributes) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 3));
  attr.finishWrite(flat::Uid(100), 3, 0, 8192);
  auto hint = attr.hintLength;
  auto mtime = attr.mtime;
  auto written = attr.written;
  EXPECT_FALSE(attr.finishTruncateFailure(flat::Uid(200), false, UtcTime::fromMicroseconds(5678)));
  EXPECT_EQ(attr.hintLength, hint);
  EXPECT_EQ(attr.mtime, mtime);
  EXPECT_EQ(attr.writer, flat::Uid(100));
  EXPECT_EQ(attr.written, written);
}

TEST(TestFuseLengthHint, PossiblyModifiedTruncateInvalidatesHintAndUpdatesMtime) {
  fuse::RcInode::DynamicAttr attr;
  attr.update(fileWithLength(0, 3));
  attr.finishWrite(flat::Uid(100), 3, 0, 8192);
  attr.mtime = UtcTime::fromMicroseconds(1234);
  auto mtime = attr.mtime;
  auto written = attr.written;
  EXPECT_TRUE(attr.finishTruncateFailure(flat::Uid(200), true, UtcTime::fromMicroseconds(5678)));
  EXPECT_FALSE(attr.hintLength);
  EXPECT_GT(attr.mtime, mtime);
  EXPECT_EQ(attr.writer, flat::Uid(200));
  EXPECT_EQ(attr.written, written + 1);
}

TEST(TestFuseSyncRetry, RejectsDeterministicFailures) {
  for (auto code : {MetaCode::kNotFound,
                    MetaCode::kNotFile,
                    MetaCode::kNoPermission,
                    MetaCode::kInvalidFileLayout,
                    MetaCode::kFileTooLarge,
                    MetaCode::kFoundBug,
                    StatusCode::kInvalidArg,
                    StatusCode::kAuthenticationFail,
                    StatusCode::kAccessDenied,
                    StatusCode::kInvalidConfig,
                    StorageClientCode::kAccessDenied,
                    StorageClientCode::kChecksumMismatch,
                    StorageClientCode::kReadOnlyServer,
                    StorageClientCode::kInvalidArg,
                    StorageClientCode::kBadConfig,
                    StorageClientCode::kProtocolMismatch,
                    RPCCode::kInvalidAddr,
                    RPCCode::kInvalidMethodID,
                    RPCCode::kInvalidServiceID,
                    RPCCode::kVerifyRequestFailed}) {
    EXPECT_FALSE(fuse::shouldRetrySyncInBackground(Status(code))) << code;
  }
}

TEST(TestFuseSyncRetry, PreservesTransientAndCanceledRequests) {
  for (auto code : {RPCCode::kTimeout,
                    RPCCode::kSendFailed,
                    RPCCode::kRequestExpired,
                    MetaCode::kBusy,
                    MetaCode::kOperationTimeout,
                    MetaCode::kRequestCanceled,
                    StorageClientCode::kRequestCanceled,
                    StorageClientCode::kTimeout,
                    TransactionCode::kMaybeCommitted,
                    StatusCode::kInterrupted,
                    StatusCode::kNotEnoughMemory,
                    StatusCode::kQueueFull}) {
    EXPECT_TRUE(fuse::shouldRetrySyncInBackground(Status(code))) << code;
  }
}

}  // namespace
}  // namespace hf3fs::test
