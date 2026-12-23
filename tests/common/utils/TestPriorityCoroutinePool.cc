#include <atomic>
#include <chrono>
#include <folly/Executor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/synchronization/Baton.h>
#include <thread>
#include <vector>

#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Duration.h"
#include "common/utils/PriorityCoroutinePool.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

struct Job {
  int v = 0;
};

TEST(TestPriorityCoroutinePool, Normal) {
  CPUExecutorGroup exec(4, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(8);

  {
    // never started: destruction should not hang
    PriorityCoroutinePool<Job> pool(config);
  }

  constexpr auto N = 100;
  PriorityCoroutinePool<Job> pool(config);
  folly::coro::Baton baton;
  std::atomic<int> sum{};
  std::atomic<int> cnt{};
  ASSERT_OK(pool.start(
      [&](Job job) -> CoTask<void> {
        sum += job.v;
        if (++cnt == N) {
          baton.post();
        }
        co_return;
      },
      exec));

  for (auto i = 1; i <= N; ++i) {
    pool.enqueue(Job{i}, static_cast<int8_t>(i % 3 - 1));
  }
  folly::coro::blockingWait(baton);
  ASSERT_EQ(sum, 5050);

  pool.stopAndJoin();
  pool.stopAndJoin();  // double stop is a no-op
}

TEST(TestPriorityCoroutinePool, HotUpdatedGrow) {
  constexpr auto N = 64;
  CPUExecutorGroup exec(8, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(1);
  PriorityCoroutinePool<Job> pool(config);

  folly::coro::Baton baton;
  std::atomic<uint32_t> cnt{};
  std::atomic<uint32_t> current{};
  std::atomic<uint32_t> maxCurrent{};
  ASSERT_OK(pool.start(
      [&](Job) -> CoTask<void> {
        auto now = ++current;
        auto max = maxCurrent.load();
        while (now > max && !maxCurrent.compare_exchange_weak(max, now)) {
        }
        config.set_coroutines_num(now + 1);
        config.update(toml::table{}, true);
        co_await folly::coro::sleep(50_ms);
        if (++cnt == N) {
          baton.post();
        }
        --current;
        co_return;
      },
      exec));

  for (auto i = 0; i < N; ++i) {
    pool.enqueue(Job{i}, 0);
  }
  folly::coro::blockingWait(baton);
  ASSERT_GT(maxCurrent.load(), 1);
}

TEST(TestPriorityCoroutinePool, Shrink) {
  constexpr auto N = 32;
  CPUExecutorGroup exec(8, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(8);
  PriorityCoroutinePool<Job> pool(config);

  folly::coro::Baton baton;
  std::atomic<uint32_t> cnt{};
  std::atomic<uint32_t> current{};
  std::atomic<uint32_t> maxCurrent{};
  ASSERT_OK(pool.start(
      [&](Job) -> CoTask<void> {
        auto now = ++current;
        auto max = maxCurrent.load();
        while (now > max && !maxCurrent.compare_exchange_weak(max, now)) {
        }
        co_await folly::coro::sleep(20_ms);
        if (++cnt == N) {
          baton.post();
        }
        --current;
        co_return;
      },
      exec));

  // shrink while idle: sentinels are consumed right away by the waiting workers
  config.set_coroutines_num(1);
  config.update(toml::table{}, true);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  for (auto i = 0; i < N; ++i) {
    pool.enqueue(Job{i}, 0);
  }
  folly::coro::blockingWait(baton);
  ASSERT_EQ(maxCurrent.load(), 1);
}

TEST(TestPriorityCoroutinePool, ShrinkThenStop) {
  CPUExecutorGroup exec(4, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(2);
  PriorityCoroutinePool<Job> pool(config);

  folly::coro::Baton block;
  std::atomic<uint32_t> started{};
  ASSERT_OK(pool.start(
      [&](Job) -> CoTask<void> {
        ++started;
        co_await block;
        co_return;
      },
      exec));

  // occupy both workers
  pool.enqueue(Job{1}, 0);
  pool.enqueue(Job{2}, 0);
  while (started.load() < 2) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // both workers are busy, so the shrink sentinel stays in the queue
  config.set_coroutines_num(1);
  config.update(toml::table{}, true);
  // these queued jobs are dropped by stopAndJoin
  pool.enqueue(Job{3}, 0);
  pool.enqueue(Job{4}, -1);

  block.post();
  pool.stopAndJoin();  // must not hang despite the stale sentinel and queued jobs
}

TEST(TestPriorityCoroutinePool, PriorityOrder) {
  CPUExecutorGroup exec(4, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(1);
  PriorityCoroutinePool<Job> pool(config);

  folly::coro::Baton block;
  folly::coro::Baton started;
  folly::coro::Baton done;
  std::vector<int> order;  // only touched by the single worker, read after `done`
  ASSERT_OK(pool.start(
      [&](Job job) -> CoTask<void> {
        if (job.v == 0) {
          started.post();
          co_await block;
        }
        order.push_back(job.v);
        if (order.size() == 4) {
          done.post();
        }
        co_return;
      },
      exec));

  pool.enqueue(Job{0}, folly::Executor::MID_PRI);  // occupies the worker
  folly::coro::blockingWait(started);
  pool.enqueue(Job{1}, folly::Executor::LO_PRI);
  pool.enqueue(Job{2}, folly::Executor::HI_PRI);
  pool.enqueue(Job{3}, folly::Executor::MID_PRI);
  block.post();
  folly::coro::blockingWait(done);
  ASSERT_EQ(order, (std::vector<int>{0, 2, 3, 1}));
}

TEST(TestPriorityCoroutinePool, StopDropsBacklog) {
  CPUExecutorGroup exec(4, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(1);
  PriorityCoroutinePool<Job> pool(config);

  folly::coro::Baton block;
  folly::coro::Baton started;
  std::atomic<uint32_t> ran{};
  ASSERT_OK(pool.start(
      [&](Job) -> CoTask<void> {
        ++ran;
        started.post();
        co_await block;
        co_return;
      },
      exec));

  pool.enqueue(Job{0}, folly::Executor::MID_PRI);  // occupies the only worker
  folly::coro::blockingWait(started);
  // backlog at the highest user priority: must still be dropped, not drained, at stop
  for (auto i = 1; i <= 10; ++i) {
    pool.enqueue(Job{i}, folly::Executor::HI_PRI);
  }

  std::thread stopper([&] { pool.stopAndJoin(); });
  // give stopAndJoin time to enqueue the exit sentinel, then let the worker finish its job: it
  // must pick the sentinel ahead of the HI_PRI backlog and exit
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  block.post();
  stopper.join();
  ASSERT_EQ(ran.load(), 1);
}

TEST(TestPriorityCoroutinePool, SetCoroutinesNumDirectly) {
  CPUExecutorGroup exec(4, "test");
  PriorityCoroutinePool<Job>::Config config;
  ASSERT_FALSE(config.set_coroutines_num(0));  // 0 is rejected by the checker
  ASSERT_TRUE(config.set_coroutines_num(1));
  PriorityCoroutinePool<Job> pool(config);

  folly::coro::Baton block;
  folly::coro::Baton second;
  ASSERT_OK(pool.start(
      [&](Job job) -> CoTask<void> {
        if (job.v == 0) {
          co_await block;
        } else {
          second.post();
        }
        co_return;
      },
      exec));

  pool.enqueue(Job{0}, 0);  // blocks the only worker
  pool.enqueue(Job{1}, 0);  // stays queued behind it
  // grow without a config update, like GcManager's hot-update callback does; only a second
  // worker can reach the queued job, so `second` posting proves the resize happened
  ASSERT_OK(pool.setCoroutinesNum(2));
  folly::coro::blockingWait(second);
  block.post();
  pool.stopAndJoin();
}

#ifdef NDEBUG
// Release only: the pool logs a handler exception at DFATAL, which aborts debug builds.
TEST(TestPriorityCoroutinePool, HandlerThrowsBeforeTask) {
  CPUExecutorGroup exec(4, "test");
  PriorityCoroutinePool<Job>::Config config;
  config.set_coroutines_num(1);
  PriorityCoroutinePool<Job> pool(config);

  folly::Baton<> done;
  auto task = [&]() -> CoTask<void> {
    done.post();
    co_return;
  };
  ASSERT_OK(pool.start(
      [&](Job job) {
        if (job.v == 0) {
          throw std::runtime_error("injected");
        }
        return task();
      },
      exec));

  pool.enqueue(Job{0}, folly::Executor::MID_PRI);
  pool.enqueue(Job{1}, folly::Executor::MID_PRI);
  ASSERT_TRUE(done.try_wait_for(std::chrono::seconds(10))) << "the job is not processed: the worker has exited";
}
#endif

}  // namespace
}  // namespace hf3fs::test
