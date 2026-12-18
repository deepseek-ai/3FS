#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "meta/components/GcDirectoryPermits.h"

namespace hf3fs::meta::server {
namespace {

using folly::coro::blockingWait;

TEST(TestGcDirectoryPermits, ReturnedLoanTransfersDirectlyToOldestBaseRequest) {
  GcDirectoryPermits permits(3);
  auto base = blockingWait(permits.acquireBase());
  auto slow = permits.tryBorrow();
  auto fast = permits.tryBorrow();
  ASSERT_TRUE(base && slow && fast);
  EXPECT_EQ(permits.available(), 0u);

  folly::ManualExecutor executor;
  auto first = permits.acquireBase().scheduleOn(&executor).start();
  executor.drain();
  auto second = permits.acquireBase().scheduleOn(&executor).start();
  executor.drain();
  SCOPE_EXIT {
    permits.close();
    executor.drain();
  };
  EXPECT_FALSE(first.isReady());
  EXPECT_FALSE(second.isReady());

  fast.reset();
  EXPECT_FALSE(permits.tryBorrow());  // The oldest waiter has yet to resume.
  executor.drain();
  ASSERT_TRUE(first.isReady());
  EXPECT_FALSE(second.isReady());
  auto firstBase = std::move(first).get();
  ASSERT_TRUE(firstBase);
  firstBase.reset();  // The slow sibling is still running.
  EXPECT_FALSE(permits.tryBorrow());
  executor.drain();
  ASSERT_TRUE(second.isReady());
  EXPECT_TRUE(std::move(second).get());
  EXPECT_EQ(permits.available(), 1u);
}

TEST(TestGcDirectoryPermits, ShrinkDrainsExistingHoldersAndGrowServesQueuedBases) {
  GcDirectoryPermits permits(3);
  auto base = blockingWait(permits.acquireBase());
  auto firstLoan = permits.tryBorrow();
  auto secondLoan = permits.tryBorrow();
  ASSERT_TRUE(base && firstLoan && secondLoan);
  permits.resize(1);

  folly::ManualExecutor executor;
  auto first = permits.acquireBase().scheduleOn(&executor).start();
  auto second = permits.acquireBase().scheduleOn(&executor).start();
  executor.drain();
  SCOPE_EXIT {
    permits.close();
    executor.drain();
  };
  firstLoan.reset();
  secondLoan.reset();
  executor.drain();
  EXPECT_FALSE(first.isReady());
  EXPECT_FALSE(second.isReady());
  EXPECT_FALSE(permits.tryBorrow());

  permits.resize(3);
  EXPECT_EQ(permits.available(), 0u);  // Both new slots are reserved before wakeup.
  executor.drain();
  ASSERT_TRUE(first.isReady());
  ASSERT_TRUE(second.isReady());
  EXPECT_TRUE(std::move(first).get());
  EXPECT_TRUE(std::move(second).get());
  EXPECT_EQ(permits.available(), 2u);
}

TEST(TestGcDirectoryPermits, CloseWakesWaitersAndPreventsAdmissionAfterResize) {
  GcDirectoryPermits permits(1);
  auto base = blockingWait(permits.acquireBase());
  ASSERT_TRUE(base);
  folly::ManualExecutor executor;
  auto first = permits.acquireBase().scheduleOn(&executor).start();
  auto second = permits.acquireBase().scheduleOn(&executor).start();
  executor.drain();
  permits.close();
  base.reset();
  permits.resize(3);
  executor.drain();
  ASSERT_TRUE(first.isReady());
  ASSERT_TRUE(second.isReady());
  EXPECT_FALSE(std::move(first).get());
  EXPECT_FALSE(std::move(second).get());
  EXPECT_FALSE(blockingWait(permits.acquireBase()));
  EXPECT_FALSE(permits.tryBorrow());
  EXPECT_EQ(permits.available(), 0u);
}

TEST(TestGcDirectoryPermits, MoveAssignmentReturnsThePreviousPermitExactlyOnce) {
  GcDirectoryPermits permits(10000);
  auto first = permits.tryBorrow();
  auto second = permits.tryBorrow();
  ASSERT_TRUE(first && second);
  *first = std::move(*second);
  second.reset();
  EXPECT_EQ(permits.available(), 9999u);
  first.reset();
  EXPECT_EQ(permits.available(), 10000u);
}

}  // namespace
}  // namespace hf3fs::meta::server
