#include <array>
#include <atomic>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <vector>

#include "common/utils/PriorityCoroutinePool.h"
#include "meta/components/GcWorkerQueue.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server {
namespace {

using P = GcWorkerPriority;
constexpr std::array lanes{P::kXLarge, P::kLarge, P::kMedium, P::kBlob, P::kSmall};

TEST(TestGcWorkerQueue, SingleWorkerServesEveryLaneAndPreservesFifo) {
  CPUExecutorGroup executor(1, "gc-test");
  PriorityCoroutinePoolConfig config;
  config.set_coroutines_num(1);
  using Job = std::pair<P::Lane, int>;
  PriorityCoroutinePool<Job, GcWorkerQueue<Job>> pool(config);

  constexpr int perLane = 40;
  for (auto lane : lanes) {
    for (int i = 0; i < perLane; ++i) pool.enqueue({lane, i}, lane);
  }
  folly::coro::Baton done;
  std::vector<Job> started;
  ASSERT_OK(pool.start(
      [&](Job job) -> CoTask<void> {
        started.push_back(job);
        if (started.size() == lanes.size() * perLane) done.post();
        co_return;
      },
      executor));
  folly::coro::blockingWait(done);
  pool.stopAndJoin();

  std::array<int, P::kCount> next{};
  for (auto [lane, i] : started) EXPECT_EQ(i, next[lane]++);
  // All five lanes remain backlogged throughout the first 50 starts. Check every
  // sliding window, including windows that straddle two scheduler cycles.
  for (int i = 0; i <= 40; ++i) {
    std::array<int, P::kCount> counts{};
    for (int j = i; j < i + 10; ++j) ++counts[started[j].first];
    EXPECT_EQ(counts, (std::array{6, 1, 1, 1, 1}));
  }
}

TEST(TestGcWorkerQueue, BorrowedRunningSlotsReturnToBackloggedLanes) {
  constexpr size_t concurrency = 16;
  GcWorkerQueue<P::Lane> queue;
  queue.setConcurrency(concurrency);
  std::vector<decltype(queue.consumer())> workers;
  for (size_t i = 0; i < 2 * concurrency; ++i) queue.addWithPriority(P::kXLarge, P::kXLarge);
  for (size_t i = 0; i < concurrency; ++i) {
    workers.push_back(queue.consumer());
    ASSERT_EQ(folly::coro::blockingWait(workers.back().co_dequeue()), P::kXLarge);
  }
  for (auto lane : lanes) {
    for (size_t i = 0; i < concurrency; ++i) queue.addWithPriority(lane, lane);
  }

  // All workers are on long XLarge jobs. The first eight completions give two actual
  // running slots to each of the other four classes, and the ninth returns to XLarge.
  std::array<size_t, P::kCount> running{concurrency};
  for (size_t i = 0; i < 9; ++i) {
    workers[i].complete();
    --running[P::kXLarge];
    auto next = folly::coro::blockingWait(workers[i].co_dequeue());
    ASSERT_TRUE(next);
    ++running[*next];
    if (i == 7) EXPECT_EQ(running, (std::array<size_t, P::kCount>{8, 2, 2, 2, 2}));
    if (i == 8) EXPECT_EQ(*next, P::kXLarge);
  }

  // A hot shrink retires workers before any backlogged job can take their slot.
  queue.setConcurrency(1);
  for (size_t i = 1; i < concurrency; ++i) queue.addUrgent(std::nullopt);
  for (size_t i = 1; i < concurrency; ++i) {
    workers[i].complete();
    EXPECT_FALSE(folly::coro::blockingWait(workers[i].co_dequeue()));
  }
  std::array<int, P::kCount> afterShrink{};
  for (size_t i = 0; i < 10; ++i) {
    workers[0].complete();
    auto next = folly::coro::blockingWait(workers[0].co_dequeue());
    ASSERT_TRUE(next);
    ++afterShrink[*next];
  }
  EXPECT_EQ(afterShrink, (std::array{6, 1, 1, 1, 1}));
  workers[0].complete();
}

TEST(TestGcWorkerQueue, MediumAndBlobShareSurplusAtEqualPriority) {
  GcWorkerQueue<P::Lane> queue;
  queue.setConcurrency(16);
  for (int i = 0; i < 16; ++i) {
    queue.addWithPriority(P::kMedium, P::kMedium);
    queue.addWithPriority(P::kBlob, P::kBlob);
    queue.addWithPriority(P::kSmall, P::kSmall);
  }
  std::array<int, P::kCount> running{};
  std::vector<decltype(queue.consumer())> workers;
  for (int i = 0; i < 16; ++i) {
    workers.push_back(queue.consumer());
    auto next = folly::coro::blockingWait(workers.back().co_dequeue());
    ASSERT_TRUE(next);
    ++running[*next];
  }
  EXPECT_EQ(running, (std::array{0, 0, 7, 7, 2}));
  for (auto &worker : workers) worker.complete();
}

TEST(TestGcWorkerQueue, StopDropsBacklogAfterShrink) {
  CPUExecutorGroup executor(1, "gc-test");
  PriorityCoroutinePoolConfig config;
  config.set_coroutines_num(5);
  PriorityCoroutinePool<int, GcWorkerQueue<int>> pool(config);
  folly::coro::Baton full, finish;
  std::atomic<int> ran{};
  ASSERT_OK(pool.start(
      [&](int) -> CoTask<void> {
        if (++ran == 5) full.post();
        co_await finish;
      },
      executor));
  for (auto lane : lanes) pool.enqueue(0, lane);
  folly::coro::blockingWait(full);
  for (auto lane : lanes) pool.enqueue(1, lane);
  ASSERT_OK(pool.setCoroutinesNum(2));
  // Queue the remaining stop sentinels while all workers are still busy.
  ASSERT_OK(pool.setCoroutinesNum(0));
  finish.post();
  pool.stopAndJoin();
  EXPECT_EQ(ran.load(), 5);
}

}  // namespace
}  // namespace hf3fs::meta::server
