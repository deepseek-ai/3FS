#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/utils/Coroutine.h"
#include "common/utils/Semaphore.h"
#include "common/utils/SemaphoreGuard.h"

namespace hf3fs::test {
namespace {

CoTask<size_t> runTask(Semaphore &sema, size_t numLoops) {
  for (size_t i = 0; i < numLoops; i++) {
    SemaphoreGuard lock(sema);
    co_await lock.coWait();
    co_await folly::coro::sleep(std::chrono::microseconds{0});
  }

  co_return numLoops;
}

CoTask<void> contendTask(Semaphore &sema, size_t numLoops) {
  for (size_t i = 0; i < numLoops; i++) {
    bool acquired = co_await sema.co_try_wait_for(std::chrono::microseconds(50 + i % 200));
    if (acquired) {
      co_await folly::coro::sleep(std::chrono::microseconds{0});
      sema.signal();
    }
  }
}

// Replicates the previous co_try_wait_for implementation, which composed co_wait() with the
// discarding folly::coro::timeout: when the timer has fired, timeout() throws FutureTimeout
// even if a token was already handed over by a concurrent signal(), leaking that token.
CoTask<void> discardStyleContendTask(folly::fibers::Semaphore &sema, size_t numLoops) {
  for (size_t i = 0; i < numLoops; i++) {
    auto result = co_await folly::coro::co_awaitTry(
        folly::coro::timeout(sema.co_wait(), std::chrono::microseconds(50 + i % 200)));
    if (!result.hasException()) {
      co_await folly::coro::sleep(std::chrono::microseconds{0});
      sema.signal();
    }
  }
}

CoTask<void> churnTask(Semaphore &sema, std::atomic<bool> &stop) {
  while (!stop.load(std::memory_order_relaxed)) {
    bool acquired = co_await sema.co_try_wait_for(std::chrono::milliseconds(1));
    if (acquired) {
      co_await folly::coro::sleep(std::chrono::microseconds{0});
      sema.signal();
    }
  }
}

std::vector<folly::SemiFuture<size_t>> startTasks(Semaphore &sema,
                                                  folly::CPUThreadPoolExecutor &threadPool,
                                                  size_t numTasks,
                                                  size_t numLoops) {
  std::vector<folly::SemiFuture<size_t>> tasks;

  for (size_t t = 0; t < numTasks; t++) {
    tasks.push_back(runTask(sema, numLoops).scheduleOn(folly::Executor::getKeepAliveToken(threadPool)).start());
  }

  return tasks;
}

TEST(TestSemaphore, Basic) {
  size_t numCpuCores = std::thread::hardware_concurrency();
  size_t numTasks = numCpuCores * 2;
  size_t numLoops = 100;

  Semaphore sema(std::max(size_t(1), numCpuCores / 2));
  folly::CPUThreadPoolExecutor threadPool(numCpuCores / 2);

  std::vector<folly::SemiFuture<size_t>> tasks = startTasks(sema, threadPool, numTasks, numLoops);
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));

  size_t sumLoops = 0;
  for (auto res : results) sumLoops += res;
  ASSERT_EQ(numTasks * numLoops, sumLoops);
}

TEST(TestSemaphore, ChangeUsableTokens) {
  size_t numCpuCores = std::thread::hardware_concurrency();
  size_t numTasks = numCpuCores * 2;
  size_t numLoops = 100;

  Semaphore sema(std::max(size_t(1), numCpuCores / 2));
  folly::CPUThreadPoolExecutor threadPool(numCpuCores / 2);

  std::vector<folly::SemiFuture<size_t>> tasks = startTasks(sema, threadPool, numTasks, numLoops);
  sema.changeUsableTokens(numTasks);
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));

  size_t sumLoops = 0;
  for (auto res : results) sumLoops += res;
  ASSERT_EQ(numTasks * numLoops, sumLoops);
}

TEST(TestSemaphore, CoTryWaitForSuccess) {
  Semaphore sema(1);
  auto acquired = folly::coro::blockingWait(sema.co_try_wait_for(std::chrono::milliseconds(100)));
  ASSERT_TRUE(acquired);
  sema.signal();
}

TEST(TestSemaphore, CoTryWaitForTimeout) {
  Semaphore sema(1);
  sema.wait();
  auto acquired = folly::coro::blockingWait(sema.co_try_wait_for(std::chrono::milliseconds(50)));
  ASSERT_FALSE(acquired);
  sema.signal();
}

TEST(TestSemaphore, CoTryWaitForSignaledBeforeTimeout) {
  Semaphore sema(1);
  sema.wait();

  std::thread signaler([&sema]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    sema.signal();
  });

  auto acquired = folly::coro::blockingWait(sema.co_try_wait_for(std::chrono::milliseconds(500)));
  ASSERT_TRUE(acquired);
  sema.signal();
  signaler.join();
}

TEST(TestSemaphore, GuardCoTryWaitForSuccess) {
  Semaphore sema(2);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    SemaphoreGuard guard(sema);
    bool acquired = co_await guard.coTryWaitFor(std::chrono::milliseconds(100));
    EXPECT_TRUE(acquired);
  }());
}

TEST(TestSemaphore, GuardCoTryWaitForTimeout) {
  Semaphore sema(1);
  sema.wait();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    SemaphoreGuard guard(sema);
    bool acquired = co_await guard.coTryWaitFor(std::chrono::milliseconds(50));
    EXPECT_FALSE(acquired);
  }());
  sema.signal();
}

TEST(TestSemaphore, ReduceIdleTakesEffectImmediately) {
  Semaphore sema(8, 16);
  sema.changeUsableTokens(2);
  ASSERT_EQ(sema.getUsableTokens(), 2);
  ASSERT_EQ(sema.getDeficit(), 0);
  ASSERT_TRUE(sema.try_wait());
  ASSERT_TRUE(sema.try_wait());
  ASSERT_FALSE(sema.try_wait());
  sema.signal();
  sema.signal();
}

TEST(TestSemaphore, ReduceWhileHeldDoesNotBlock) {
  Semaphore sema(4, 8);
  for (int i = 0; i < 4; i++) ASSERT_TRUE(sema.try_wait());

  // All tokens are held; the old implementation would block here forever.
  sema.changeUsableTokens(1);
  ASSERT_EQ(sema.getUsableTokens(), 1);
  ASSERT_EQ(sema.getDeficit(), 3);
  ASSERT_FALSE(sema.try_wait());

  for (int i = 0; i < 4; i++) sema.signal();
  ASSERT_EQ(sema.getDeficit(), 0);
  ASSERT_TRUE(sema.try_wait());
  ASSERT_FALSE(sema.try_wait());
  sema.signal();
}

TEST(TestSemaphore, ReducePartiallyAvailable) {
  Semaphore sema(4, 8);
  ASSERT_TRUE(sema.try_wait());
  ASSERT_TRUE(sema.try_wait());

  sema.changeUsableTokens(1);
  ASSERT_EQ(sema.getDeficit(), 1);

  sema.signal();
  ASSERT_EQ(sema.getDeficit(), 0);
  sema.signal();
  ASSERT_TRUE(sema.try_wait());
  ASSERT_FALSE(sema.try_wait());
  sema.signal();
}

TEST(TestSemaphore, RaiseCancelsDeficit) {
  Semaphore sema(4, 8);
  for (int i = 0; i < 4; i++) ASSERT_TRUE(sema.try_wait());

  sema.changeUsableTokens(1);
  ASSERT_EQ(sema.getDeficit(), 3);
  sema.changeUsableTokens(3);
  ASSERT_EQ(sema.getDeficit(), 1);

  for (int i = 0; i < 4; i++) sema.signal();
  ASSERT_EQ(sema.getDeficit(), 0);
  for (int i = 0; i < 3; i++) ASSERT_TRUE(sema.try_wait());
  ASSERT_FALSE(sema.try_wait());
  for (int i = 0; i < 3; i++) sema.signal();
}

TEST(TestSemaphore, RaiseBeyondDeficitSignalsFreshTokens) {
  Semaphore sema(4, 8);
  for (int i = 0; i < 4; i++) ASSERT_TRUE(sema.try_wait());

  sema.changeUsableTokens(2);
  ASSERT_EQ(sema.getDeficit(), 2);
  sema.changeUsableTokens(8);
  ASSERT_EQ(sema.getDeficit(), 0);

  for (int i = 0; i < 4; i++) ASSERT_TRUE(sema.try_wait());
  ASSERT_FALSE(sema.try_wait());
  for (int i = 0; i < 8; i++) sema.signal();
  for (int i = 0; i < 8; i++) ASSERT_TRUE(sema.try_wait());
  ASSERT_FALSE(sema.try_wait());
  for (int i = 0; i < 8; i++) sema.signal();
}

// Characterization test: proves the old discarding-timeout usage loses tokens under
// contention. If a folly upgrade ever makes this fail (no leak), timeout() semantics
// changed and co_try_wait_for can be revisited.
TEST(TestSemaphore, FollyCoroTimeoutDiscardLeaksTokens) {
  constexpr size_t kTokens = 2;
  constexpr size_t kTasks = 8;
  constexpr size_t kLoops = 300;
  constexpr size_t kMaxBatches = 5;

  folly::fibers::Semaphore raw(kTokens);
  folly::CPUThreadPoolExecutor threadPool(4);

  size_t available = kTokens;
  for (size_t batch = 0; batch < kMaxBatches && available == kTokens; batch++) {
    std::vector<folly::SemiFuture<folly::Unit>> tasks;
    for (size_t t = 0; t < kTasks; t++) {
      tasks.push_back(
          discardStyleContendTask(raw, kLoops).scheduleOn(folly::Executor::getKeepAliveToken(threadPool)).start());
    }
    folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
    available = raw.getAvailableTokens();
  }

  ASSERT_LT(available, kTokens);
}

// Companion of FollyCoroTimeoutDiscardLeaksTokens: the same workload against the
// timeoutNoDiscard-based co_try_wait_for must conserve all tokens.
TEST(TestSemaphore, CoTryWaitForNoTokenLeakUnderContention) {
  constexpr size_t kTokens = 2;
  constexpr size_t kTasks = 8;
  constexpr size_t kLoops = 300;

  Semaphore sema(kTokens, 16);
  folly::CPUThreadPoolExecutor threadPool(4);

  std::vector<folly::SemiFuture<folly::Unit>> tasks;
  for (size_t t = 0; t < kTasks; t++) {
    tasks.push_back(contendTask(sema, kLoops).scheduleOn(folly::Executor::getKeepAliveToken(threadPool)).start());
  }
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));

  ASSERT_EQ(sema.getDeficit(), 0);
  size_t recovered = 0;
  while (sema.try_wait()) recovered++;
  ASSERT_EQ(recovered, kTokens);
  for (size_t i = 0; i < recovered; i++) sema.signal();
}

TEST(TestSemaphore, ChangeUsableTokensUnderLoadConservesTokens) {
  Semaphore sema(4, 32);
  folly::CPUThreadPoolExecutor threadPool(4);
  std::atomic<bool> stop{false};

  std::vector<folly::SemiFuture<folly::Unit>> tasks;
  for (size_t t = 0; t < 8; t++) {
    tasks.push_back(churnTask(sema, stop).scheduleOn(folly::Executor::getKeepAliveToken(threadPool)).start());
  }

  for (int round = 0; round < 100; round++) {
    sema.changeUsableTokens(1 + (round * 7) % 32);
  }
  sema.changeUsableTokens(4);

  stop = true;
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));

  size_t recovered = 0;
  while (sema.try_wait()) recovered++;
  ASSERT_EQ(recovered, sema.getUsableTokens() + sema.getDeficit());
}

}  // namespace
}  // namespace hf3fs::test
