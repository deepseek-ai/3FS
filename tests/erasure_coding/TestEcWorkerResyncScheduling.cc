#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/synchronization/Baton.h>
#include <thread>

#include "common/utils/BackgroundRunner.h"
#include "ec_worker/background/ResyncCoordinator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::testing {
namespace {
using namespace ec_worker::server;
using folly::coro::blockingWait;

TEST(TestEcResyncScheduling, EveryCoordinatorRunsWithOneWorkerAndOneQueueSlot) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  config.set_queue_size(1);
  DynamicCoroutinesPool pool(config);
  ASSERT_OK(pool.start());
  folly::CPUThreadPoolExecutor control(1);
  BackgroundRunner runner(folly::Executor::getKeepAliveToken(control));
  CancellationSource cancel;
  constexpr size_t count = 8;
  std::atomic<size_t> started{0};
  folly::Baton<> allStarted;
  SCOPE_EXIT {
    cancel.requestCancellation();
    blockingWait(runner.stopAll());
    pool.stopAndJoin();
  };
  for (size_t i = 0; i < count; ++i) {
    ASSERT_TRUE(runner.startOnce(fmt::format("test-{}", i), [&, first = true]() mutable -> CoTask<void> {
      while (!cancel.isCancellationRequested()) {
        auto step = [&]() -> CoTryTask<ResyncAction> {
          if (std::exchange(first, false) && ++started == count) allStarted.post();
          co_return ResyncAction::NEED_SLEEP;
        };
        auto result = co_await runResyncStep(pool, cancel.getToken(), step());
        CO_ASSERT_OK(result);
      }
    }));
  }
  EXPECT_TRUE(allStarted.try_wait_for(std::chrono::seconds(10)));
}

TEST(TestEcResyncScheduling, CancellationDrainsAnAdmittedStepAndFullQueue) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  config.set_queue_size(1);
  DynamicCoroutinesPool pool(config);
  ASSERT_OK(pool.start());
  folly::CPUThreadPoolExecutor control(1);
  BackgroundRunner runner(folly::Executor::getKeepAliveToken(control));
  CancellationSource cancel;
  folly::Baton<> entered, submitted, stoppingRequested, stopped;
  std::atomic<size_t> submitting{0}, finished{0};
  std::atomic<bool> firstEntry{true}, firstStop{true};
  folly::coro::Baton hold;
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(runner.startOnce(fmt::format("test-{}", i), [&]() -> CoTask<void> {
      auto token = co_await folly::coro::co_current_cancellation_token;
      folly::CancellationCallback onStop(token, [&] {
        if (firstStop.exchange(false)) stoppingRequested.post();
      });
      if (++submitting == 4) submitted.post();
      auto step = [&]() -> CoTryTask<ResyncAction> {
        if (firstEntry.exchange(false)) entered.post();
        // An admitted RPC may finish after cancellation instead of observing it.
        co_await hold;
        ++finished;
        co_return ResyncAction::CONTINUE;
      };
      co_await runResyncStep(pool, cancel.getToken(), step());
    }));
  }
  EXPECT_TRUE(entered.try_wait_for(std::chrono::seconds(10)));
  EXPECT_TRUE(submitted.try_wait_for(std::chrono::seconds(10)));
  cancel.requestCancellation();
  std::thread stopper([&] {
    blockingWait(runner.stopAll());
    stopped.post();
  });
  SCOPE_EXIT {
    hold.post();
    stopper.join();
  };
  EXPECT_TRUE(stoppingRequested.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(finished, 0);
  EXPECT_FALSE(stopped.try_wait());
  hold.post();
  EXPECT_TRUE(stopped.try_wait_for(std::chrono::seconds(10)));
  EXPECT_GE(finished, 1);
  EXPECT_LE(finished, 2);
  ASSERT_OK(pool.stopAndJoin());
}
}  // namespace
}  // namespace hf3fs::testing
