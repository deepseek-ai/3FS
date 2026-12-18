#include <algorithm>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <vector>

#include "storage/service/UserQosFairQueue.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

using folly::coro::blockingWait;
using Charge = UserQosFairQueue::Charge;

TEST(TestUserQosFairQueue, IdleTenantCanUseTheFullDiskDepth) {
  UserQosFairQueue queue;
  auto acquire = [&](uint32_t uid, uint64_t ios) {
    return blockingWait(queue.acquire(uid, {{0, ios, ios}}, /*maxInFlight=*/3, /*maxPendingPerUid=*/4, 0_ms));
  };
  auto first = acquire(1, 2);
  auto second = acquire(1, 1);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_FALSE(acquire(2, 1));
  first.reset();
  EXPECT_TRUE(acquire(2, 2));
  EXPECT_FALSE(acquire(1, 3));
  second.reset();
  // An indivisible batch larger than the depth can run alone and occupies the entire disk.
  auto large = acquire(1, 7);
  ASSERT_TRUE(large);
  EXPECT_FALSE(acquire(2, 1));
  large.reset();
  EXPECT_TRUE(acquire(1, 3));
}

CoTask<void> recordGrant(UserQosFairQueue &queue, uint32_t uid, uint64_t cost, std::vector<uint32_t> &order) {
  auto permit = co_await queue.acquire(uid, {{0, cost, 1}}, 1, 64, 5_s);
  EXPECT_TRUE(permit);
  if (permit) order.push_back(uid);
}

TEST(TestUserQosFairQueue, LaterTenantGetsServiceProportionalToIoCost) {
  UserQosFairQueue queue;
  std::vector<uint32_t> order;
  folly::ManualExecutor executor;
  auto held = blockingWait(queue.acquire(99, {{0, 1, 1}}, 1, 64, 0_ms));
  ASSERT_TRUE(held);
  std::vector<folly::SemiFuture<folly::Unit>> requests;
  // A fills its queue before B arrives. The executor runs admission for every request
  // while the disk is held, so the dispatch order does not depend on thread timing.
  for (int i = 0; i < 16; ++i) requests.push_back(recordGrant(queue, 1, 4, order).scheduleOn(&executor).start());
  for (int i = 0; i < 32; ++i) requests.push_back(recordGrant(queue, 2, 1, order).scheduleOn(&executor).start());
  executor.drain();
  EXPECT_TRUE(order.empty());
  held.reset();
  executor.drain();
  ASSERT_EQ(order.size(), requests.size());
  // The first 20 grants should deliver about 16 cost units to each tenant.
  const auto small = std::count(order.begin(), order.begin() + 20, 2);
  EXPECT_GE(small, 15);
  EXPECT_LE(small, 17);
  EXPECT_EQ(std::count(order.begin(), order.end(), 1), 16);
  EXPECT_EQ(std::count(order.begin(), order.end(), 2), 32);
}

TEST(TestUserQosFairQueue, NewlyActiveTenantCanStartAnExpensiveIoAndRepaysItsCost) {
  UserQosFairQueue queue;
  std::vector<uint32_t> order;
  folly::ManualExecutor executor;
  auto held = blockingWait(queue.acquire(1, {{0, 1, 1}}, 1, 64, 0_ms));
  ASSERT_TRUE(held);
  std::vector<folly::SemiFuture<folly::Unit>> requests;
  for (int i = 0; i < 24; ++i) requests.push_back(recordGrant(queue, 1, 1, order).scheduleOn(&executor).start());
  const std::vector<Charge> expensive{{0, 1000, 1}};
  auto initial = queue.acquire(2, expensive, 1, 64, 5_s).scheduleOn(&executor).start();
  executor.drain();
  held.reset();
  executor.drain();
  ASSERT_TRUE(initial.isReady());
  EXPECT_LE(order.size(), 2);
  auto permit = std::move(initial).get();
  ASSERT_TRUE(permit);
  permit.reset();
  // The uid's FIFO was empty while its expensive request ran. Submitting its next
  // request serially preserves the service already received while uid 1 is backlogged.
  auto next = queue.acquire(2, expensive, 1, 64, 5_s).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_EQ(order.size(), requests.size());
  ASSERT_TRUE(next.isReady());
  EXPECT_TRUE(std::move(next).get());
}

TEST(TestUserQosFairQueue, MultiDiskWaitDoesNotHoldFreeDiskCapacity) {
  UserQosFairQueue queue;
  folly::ManualExecutor executor;
  const std::vector<Charge> both{{0, 1, 1}, {1, 1, 1}};
  auto held = blockingWait(queue.acquire(1, {{1, 1, 1}}, 1, 4, 0_ms));
  ASSERT_TRUE(held);
  auto waiting = queue.acquire(2, both, 1, 4, 5_s).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(waiting.isReady());
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(blockingWait(queue.acquire(3, {{0, 1, 1}}, 1, 4, 0_ms)));
  }
  auto borrowed = blockingWait(queue.acquire(3, {{0, 1, 1}}, 1, 4, 0_ms));
  ASSERT_TRUE(borrowed);
  held.reset();
  executor.drain();
  EXPECT_FALSE(waiting.isReady());
  // Once both disks can drain, fresh backfill must yield to the older batch.
  auto later = queue.acquire(4, {{0, 1, 1}}, 1, 4, 5_s).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(later.isReady());
  borrowed.reset();
  executor.drain();
  ASSERT_TRUE(waiting.isReady());
  auto permits = std::move(waiting).get();
  ASSERT_TRUE(permits);
  EXPECT_FALSE(blockingWait(queue.acquire(3, {{0, 1, 1}}, 1, 4, 0_ms)));
  EXPECT_FALSE(blockingWait(queue.acquire(3, {{1, 1, 1}}, 1, 4, 0_ms)));
  permits.reset();
  executor.drain();
  ASSERT_TRUE(later.isReady());
  EXPECT_TRUE(std::move(later).get());
  EXPECT_TRUE(blockingWait(queue.acquire(1, both, 1, 4, 0_ms)));
}

TEST(TestUserQosFairQueue, OverlappingBatchesCanSubmitTheirDisksInOppositeOrder) {
  UserQosFairQueue queue;
  folly::ManualExecutor executor;
  const std::vector<Charge> forward{{0, 1, 1}, {1, 1, 1}};
  const std::vector<Charge> reverse{forward[1], forward[0]};
  auto held = blockingWait(queue.acquire(1, forward, 1, 4, 0_ms));
  ASSERT_TRUE(held);
  auto left = queue.acquire(2, forward, 1, 4, 5_s).scheduleOn(&executor).start();
  auto right = queue.acquire(3, reverse, 1, 4, 5_s).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(left.isReady());
  EXPECT_FALSE(right.isReady());
  held.reset();
  executor.drain();
  ASSERT_NE(left.isReady(), right.isReady());
  auto &first = left.isReady() ? left : right;
  auto &second = left.isReady() ? right : left;
  EXPECT_TRUE(std::move(first).get());
  executor.drain();
  ASSERT_TRUE(second.isReady());
  EXPECT_TRUE(std::move(second).get());
}

TEST(TestUserQosFairQueue, CancellingAQueuedBatchReleasesEveryPendingSlot) {
  UserQosFairQueue queue;
  folly::ManualExecutor executor;
  const std::vector<Charge> both{{0, 1, 1}, {1, 1, 1}};
  auto held = blockingWait(queue.acquire(1, both, 1, 1, 0_ms));
  ASSERT_TRUE(held);
  folly::CancellationSource cancel;
  auto cancelled = folly::coro::co_withCancellation(cancel.getToken(), queue.acquire(2, both, 1, 1, 5_s))
                       .scheduleOn(&executor)
                       .start();
  executor.drain();
  EXPECT_FALSE(cancelled.isReady());
  cancel.requestCancellation();
  executor.drain();
  ASSERT_TRUE(cancelled.isReady());
  EXPECT_FALSE(std::move(cancelled).get());
  auto replacement = queue.acquire(2, both, 1, 1, 5_s).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(replacement.isReady());
  held.reset();
  executor.drain();
  ASSERT_TRUE(replacement.isReady());
  EXPECT_TRUE(std::move(replacement).get());
}

TEST(TestUserQosFairQueue, PendingLimitIsPerTenantAndExpiredRequestsReleaseCapacity) {
  UserQosFairQueue queue;
  folly::ManualExecutor executor;
  const std::vector<Charge> charges{{0, 1, 1}};
  auto held = blockingWait(queue.acquire(1, charges, 1, 1, 0_ms));
  ASSERT_TRUE(held);
  // A stopped disk must still wake a waiter whose deadline has expired.
  EXPECT_FALSE(blockingWait(queue.acquire(2, charges, 1, 1, 5_ms)));
  auto first = queue.acquire(2, charges, 1, 1, 5_s).scheduleOn(&executor).start();
  auto overflow = queue.acquire(2, charges, 1, 1, 5_s).scheduleOn(&executor).start();
  auto other = queue.acquire(3, charges, 1, 1, 5_s).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(first.isReady());
  ASSERT_TRUE(overflow.isReady());
  EXPECT_FALSE(std::move(overflow).get());
  EXPECT_FALSE(other.isReady());
  held.reset();
  executor.drain();
  ASSERT_NE(first.isReady(), other.isReady());
  auto &admitted = first.isReady() ? first : other;
  auto &next = first.isReady() ? other : first;
  EXPECT_TRUE(std::move(admitted).get());
  executor.drain();
  ASSERT_TRUE(next.isReady());
  EXPECT_TRUE(std::move(next).get());
}

}  // namespace
}  // namespace hf3fs::storage::test
