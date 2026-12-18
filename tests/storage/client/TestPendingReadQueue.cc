#include <atomic>
#include <chrono>
#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/synchronization/Baton.h>
#include <future>
#include <gtest/gtest.h>
#include <stdexcept>

#include "client/storage/PendingReadQueue.h"

namespace hf3fs::storage::client {
namespace {

struct ComparisonGate {
  std::atomic<bool> armed{true};
  std::atomic<bool> timedOut{false};
  folly::Baton<> entered;
  folly::Baton<> release;
};

struct QueueParams {
  ComparisonGate *gate;

  bool operator==(const QueueParams &other) const {
    // Pause one enqueue inside its critical section without exposing the lock.
    if (gate->armed.exchange(false)) {
      gate->entered.post();
      gate->timedOut = !gate->release.try_wait_for(std::chrono::seconds(10));
    }
    return gate == other.gate;
  }
};

TEST(PendingReadQueue, ContendedEnqueueAndSealAllowExecutorProgress) {
  for (bool sealFirst : {false, true}) {
    for (bool cancel : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "sealFirst=" << sealFirst << " cancel=" << cancel);
      ComparisonGate gate;
      QueueParams params{&gate};
      PendingReadQueue<QueueParams, int> queue(1);
      PendingReadQueue<QueueParams, int> otherQueue(2);
      folly::ManualExecutor executor;
      folly::CancellationSource shutdown;
      auto initial = folly::coro::blockingWait(queue.enqueue(params, 1, 1, 4, 4, 16));
      auto owner = std::async(std::launch::async,
                              [&] { return folly::coro::blockingWait(queue.enqueue(params, 2, 1, 4, 4, 16)); });
      bool released = false;
      SCOPE_EXIT {
        // Baton permits only one post, including cleanup after an early assertion.
        if (!released) gate.release.post();
        if (owner.valid()) owner.wait();
        executor.drain();
      };
      ASSERT_TRUE(gate.entered.try_wait_for(std::chrono::seconds(10)));

      auto startEnqueue = [&] {
        return folly::coro::co_withCancellation(shutdown.getToken(), queue.enqueue(params, 3, 1, 4, 4, 16))
            .scheduleOn(&executor)
            .start();
      };
      auto startSeal = [&] {
        return folly::coro::co_withCancellation(shutdown.getToken(), queue.seal(initial.batch))
            .scheduleOn(&executor)
            .start();
      };
      auto [enqueued, sealed] = [&] {
        if (sealFirst) {
          auto seal = startSeal();
          executor.drain();
          auto enqueue = startEnqueue();
          executor.drain();
          return std::pair{std::move(enqueue), std::move(seal)};
        }
        auto enqueue = startEnqueue();
        executor.drain();
        auto seal = startSeal();
        executor.drain();
        return std::pair{std::move(enqueue), std::move(seal)};
      }();
      bool progressed = false;
      executor.add([&] { progressed = true; });
      executor.drain();
      EXPECT_TRUE(progressed);
      EXPECT_FALSE(enqueued.isReady());
      EXPECT_FALSE(sealed.isReady());

      // A busy node must not prevent another node from using or draining
      // its queue, even with enqueue and seal already waiting here.
      for (int value : {4, 5}) {
        auto independent = otherQueue.enqueue(params, value, 1, 4, 4, 16).scheduleOn(&executor).start();
        executor.drain();
        ASSERT_TRUE(independent.isReady());
        auto result = std::move(independent).get();
        EXPECT_TRUE(result.sender);
        EXPECT_NE(result.batch, initial.batch);
        EXPECT_EQ(result.batch->node, 2);
        EXPECT_EQ(result.batch->entries, (std::vector<int>{value}));
        auto sealIndependent = otherQueue.seal(result.batch).scheduleOn(&executor).start();
        executor.drain();
        ASSERT_TRUE(sealIndependent.isReady());
        std::move(sealIndependent).get();
      }
      EXPECT_FALSE(enqueued.isReady());
      EXPECT_FALSE(sealed.isReady());
      if (cancel) shutdown.requestCancellation();

      gate.release.post();
      released = true;
      auto joined = owner.get();
      executor.drain();
      EXPECT_FALSE(gate.timedOut.load());
      EXPECT_FALSE(joined.sender);
      EXPECT_EQ(joined.batch, initial.batch);
      EXPECT_EQ(initial.batch->node, 1);
      ASSERT_TRUE(enqueued.isReady());
      ASSERT_TRUE(sealed.isReady());
      auto next = std::move(enqueued).get();
      std::move(sealed).get();
      // Mutex acquisition is non-cancellable: queued mutations still finish.
      EXPECT_EQ(next.sender, sealFirst);
      EXPECT_EQ(next.batch == initial.batch, !sealFirst);
      EXPECT_EQ(initial.batch->entries, sealFirst ? (std::vector<int>{1, 2}) : (std::vector<int>{1, 2, 3}));
      EXPECT_EQ(initial.batch->ops, sealFirst ? 2 : 3);
      EXPECT_EQ(initial.batch->bytes, sealFirst ? 8 : 12);

      // Repeated sealing must not remove a replacement batch for the same node.
      folly::coro::blockingWait(queue.seal(initial.batch));
      auto fresh = folly::coro::blockingWait(queue.enqueue(params, 4, 1, 4, 4, 16));
      EXPECT_NE(fresh.batch, initial.batch);
      EXPECT_EQ(fresh.sender, !sealFirst);
      EXPECT_EQ(fresh.batch->entries, sealFirst ? (std::vector<int>{3, 4}) : (std::vector<int>{4}));
      folly::coro::blockingWait(queue.seal(fresh.batch));
    }
  }
}

struct ThrowingValue {
  static inline int movesBeforeThrow = -1;
  ThrowingValue() = default;
  ThrowingValue(ThrowingValue &&) {
    if (movesBeforeThrow == 0) throw std::runtime_error("injected append failure");
    if (movesBeforeThrow > 0) --movesBeforeThrow;
  }
};

TEST(PendingReadQueue, FailedEnqueueDoesNotLeaveBatchWithoutSender) {
  const int params = 1;
  int failures = 0;
  int successes = 0;
  for (int failAfter = 0; failAfter < 8; ++failAfter) {
    SCOPED_TRACE(failAfter);
    PendingReadQueue<int, ThrowingValue> queue(1);
    // Construct the lazy coroutine before arming failures so they occur in
    // append, not while moving the value into the coroutine frame.
    auto initialTask = queue.enqueue(params, ThrowingValue{}, 1, 4, 4, 16);
    ThrowingValue::movesBeforeThrow = failAfter;
    SCOPE_EXIT { ThrowingValue::movesBeforeThrow = -1; };
    try {
      auto initial = folly::coro::blockingWait(std::move(initialTask));
      folly::coro::blockingWait(queue.seal(initial.batch));
      ++successes;
    } catch (const std::runtime_error &) {
      ++failures;
    }
    ThrowingValue::movesBeforeThrow = -1;
    auto next = folly::coro::blockingWait(queue.enqueue(params, ThrowingValue{}, 1, 4, 4, 16));
    EXPECT_TRUE(next.sender);
    EXPECT_EQ(next.batch->entries.size(), 1);
    folly::coro::blockingWait(queue.seal(next.batch));
  }
  EXPECT_GT(failures, 0);
  EXPECT_GT(successes, 0);
}

}  // namespace
}  // namespace hf3fs::storage::client
