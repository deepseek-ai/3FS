#include <array>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <gtest/gtest.h>
#include <stdexcept>

#include "common/utils/BoundedQueue.h"
#include "common/utils/IsolatedCancellation.h"

namespace hf3fs::test {
namespace {

TEST(TestIsolatedCancellation, IndependentWorkersInheritShutdownAndExecutor) {
  folly::CancellationSource shutdown;
  std::array<folly::CancellationToken, 2> tokens;
  folly::ManualExecutor firstExecutor;
  folly::ManualExecutor secondExecutor;
  BoundedQueue<int> jobs(2);
  auto descendant = [&](size_t index, folly::Executor *executor) -> CoTask<void> {
    tokens[index] = co_await folly::coro::co_current_cancellation_token;
    EXPECT_EQ(co_await folly::coro::co_current_executor, executor);
    co_await jobs.co_dequeue();
  };
  auto worker = [&](size_t index, folly::Executor *executor) -> CoTask<void> {
    auto token = co_await folly::coro::co_current_cancellation_token;
    EXPECT_NE(token, shutdown.getToken());
    EXPECT_EQ(co_await folly::coro::co_current_executor, executor);
    co_await descendant(index, executor);
  };
  auto first =
      folly::coro::co_withCancellation(shutdown.getToken(), withIsolatedCancellation(worker(0, &firstExecutor)))
          .scheduleOn(&firstExecutor)
          .start();
  auto second =
      folly::coro::co_withCancellation(shutdown.getToken(), withIsolatedCancellation(worker(1, &secondExecutor)))
          .scheduleOn(&secondExecutor)
          .start();
  SCOPE_EXIT {
    shutdown.requestCancellation();
    firstExecutor.drain();
    secondExecutor.drain();
  };
  firstExecutor.drain();
  secondExecutor.drain();
  EXPECT_FALSE(first.isReady());
  EXPECT_FALSE(second.isReady());
  EXPECT_TRUE(tokens[0].canBeCancelled());
  EXPECT_TRUE(tokens[1].canBeCancelled());
  EXPECT_NE(tokens[0], tokens[1]);
  EXPECT_NE(tokens[0], shutdown.getToken());
  EXPECT_NE(tokens[1], shutdown.getToken());

  shutdown.requestCancellation();
  firstExecutor.drain();
  secondExecutor.drain();
  ASSERT_TRUE(first.isReady());
  ASSERT_TRUE(second.isReady());
  EXPECT_THROW(std::move(first).get(), folly::OperationCancelled);
  EXPECT_THROW(std::move(second).get(), folly::OperationCancelled);
  EXPECT_TRUE(tokens[0].isCancellationRequested());
  EXPECT_TRUE(tokens[1].isCancellationRequested());
  // Canceled queue waiters must be removed, leaving the queue usable.
  ASSERT_TRUE(jobs.try_enqueue(42));
  EXPECT_EQ(jobs.try_dequeue(), std::optional<int>{42});
}

TEST(TestIsolatedCancellation, ShutdownBeforeWorkerStarts) {
  folly::CancellationSource shutdown;
  shutdown.requestCancellation();
  folly::ManualExecutor executor;
  BoundedQueue<int> jobs(1);
  auto worker = [&]() -> CoTask<void> {
    auto token = co_await folly::coro::co_current_cancellation_token;
    EXPECT_NE(token, shutdown.getToken());
    EXPECT_TRUE(token.isCancellationRequested());
    co_await jobs.co_dequeue();
  };
  auto future = folly::coro::co_withCancellation(shutdown.getToken(), withIsolatedCancellation(worker()))
                    .scheduleOn(&executor)
                    .start();
  executor.drain();
  ASSERT_TRUE(future.isReady());
  EXPECT_THROW(std::move(future).get(), folly::OperationCancelled);
}

TEST(TestIsolatedCancellation, CompletedWorkerRemovesParentLink) {
  folly::CancellationSource shutdown;
  folly::ManualExecutor executor;
  auto worker = []() -> CoTask<folly::CancellationToken> {
    co_return co_await folly::coro::co_current_cancellation_token;
  };
  auto future = folly::coro::co_withCancellation(shutdown.getToken(), withIsolatedCancellation(worker()))
                    .scheduleOn(&executor)
                    .start();
  executor.drain();
  ASSERT_TRUE(future.isReady());
  auto token = std::move(future).get();
  EXPECT_NE(token, shutdown.getToken());
  EXPECT_FALSE(token.canBeCancelled());
  shutdown.requestCancellation();
  EXPECT_FALSE(token.isCancellationRequested());
}

TEST(TestIsolatedCancellation, FailedWorkerRemovesParentLink) {
  folly::CancellationSource shutdown;
  folly::CancellationToken token;
  folly::ManualExecutor executor;
  auto worker = [&]() -> CoTask<void> {
    token = co_await folly::coro::co_current_cancellation_token;
    throw std::runtime_error("worker failure");
  };
  auto future = folly::coro::co_withCancellation(shutdown.getToken(), withIsolatedCancellation(worker()))
                    .scheduleOn(&executor)
                    .start();
  executor.drain();
  ASSERT_TRUE(future.isReady());
  EXPECT_THROW(std::move(future).get(), std::runtime_error);
  EXPECT_FALSE(token.canBeCancelled());
  shutdown.requestCancellation();
  EXPECT_FALSE(token.isCancellationRequested());
}

}  // namespace
}  // namespace hf3fs::test
