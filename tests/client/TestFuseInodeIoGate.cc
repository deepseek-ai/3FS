#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <gtest/gtest.h>

#include "fuse/FuseClients.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
TEST(TestFuseInodeIoGate, ConcurrentWritesDrainBeforeTruncateAndLateWritesWaitForPublication) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    InodeIoGate gate;
    folly::coro::Baton both, attempted, lateAttempted, releaseOne, releaseTwo, oneDone, entered, releaseTruncate;
    int writers = 0;
    bool truncating = false, published = false;
    auto writer = [&](bool first) -> CoTask<void> {
      {
        auto lock = co_await gate.mutex.co_scoped_lock_shared();
        if (++writers == 2) both.post();
        if (first)
          co_await releaseOne;
        else
          co_await releaseTwo;
        CO_ASSERT_FALSE(truncating);
      }
      if (first) oneDone.post();
    };
    auto truncate = [&]() -> CoTask<void> {
      co_await both;
      attempted.post();
      auto lock = co_await gate.mutex.co_scoped_lock();
      truncating = true;
      entered.post();
      co_await releaseTruncate;
      // The lock covers the final metadata/cache publication too.
      published = true;
    };
    auto late = [&]() -> CoTask<void> {
      co_await attempted;
      lateAttempted.post();
      auto lock = co_await gate.mutex.co_scoped_lock_shared();
      CO_ASSERT_TRUE(published);
    };
    auto control = [&]() -> CoTask<void> {
      co_await lateAttempted;
      CO_ASSERT_FALSE(truncating);
      releaseOne.post();
      co_await oneDone;
      CO_ASSERT_FALSE(truncating);
      releaseTwo.post();
      co_await entered;
      CO_ASSERT_FALSE(published);
      releaseTruncate.post();
    };
    co_await folly::coro::collectAll(writer(true), writer(false), truncate(), late(), control());
  }());
}

TEST(TestFuseInodeIoGate, BatchLocksInodesAndReleasesLocksOnScopeExit) {
  InodeIoGate first, second;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    InodeIoGate::Gates batch;
    batch.emplace_back(meta::InodeId(2), &second);
    batch.emplace_back(meta::InodeId(1), &first);
    {
      auto locks = co_await InodeIoGate::lockWrites(std::move(batch));
      CO_ASSERT_EQ(locks.size(), 2);
      CO_ASSERT_FALSE(first.mutex.try_lock());
      CO_ASSERT_FALSE(second.mutex.try_lock());
    }
    CO_ASSERT_TRUE(first.mutex.try_lock());
    first.mutex.unlock();
    CO_ASSERT_TRUE(second.mutex.try_lock());
    second.mutex.unlock();
  }());
}

TEST(TestFuseInodeIoGate, CleanCloseDropsDirtyEntryButRetainsBuffersAndConcurrentWrites) {
  Inode inode{meta::InodeId(43), meta::InodeData{meta::File()}};
  auto ptr = std::make_shared<RcInode>(inode, 1, SteadyClock::now());
  CoroSynchronized<std::set<InodeId>> dirty;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    (co_await dirty.coLock())->insert(inode.id);
    ptr->writeBuf = std::make_shared<InodeWriteBuf>();
    ptr->writeBuf->len = 17;
    CO_ASSERT_FALSE(co_await ptr->clearDirtyIfClean(dirty));
    ptr->writeBuf->len = 0;
    (co_await ptr->dynamicAttr.coLock())->written = 1;
    CO_ASSERT_FALSE(co_await ptr->clearDirtyIfClean(dirty));
    (co_await ptr->dynamicAttr.coLock())->synced = 1;
    CO_ASSERT_TRUE(co_await ptr->clearDirtyIfClean(dirty));
    CO_ASSERT_TRUE((co_await dirty.coSharedLock())->empty());
  }());
}

}  // namespace hf3fs::fuse
