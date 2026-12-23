#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>

#include "common/utils/CoroutinesPool.h"
#include "common/utils/CountDownLatch.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

void testCoroutinesPool(bool enableWorkStealing) {
  struct Job {
    int cnt = 0;
  };

  folly::CPUThreadPoolExecutor executor(4);

  CoroutinesPool<Job>::Config config;
  config.set_enable_work_stealing(enableWorkStealing);
  CoroutinesPool<Job> pool(config, &executor);

  SCOPE_EXIT { pool.stopAndJoin(); };

  int n = 100;
  CountDownLatch latch(2 * n);

  std::atomic<int> sum = 0;
  pool.start([&sum, &latch](Job job) -> CoTask<void> {
    sum += job.cnt;
    latch.countDown();
    co_return;
  });

  for (auto i = 0; i < n; ++i) {
    pool.enqueueSync(Job{i + 1});
    folly::coro::blockingWait(pool.enqueue(Job{i}));
  }

  folly::coro::blockingWait(latch.wait());

  ASSERT_EQ(sum, 10000);
}

TEST(TestCoroutinesPool, Normal) { testCoroutinesPool(false); }

TEST(TestCoroutinesPool, WorkStealing) { testCoroutinesPool(true); }

// regression test: with work stealing enabled, workers used to misinterpret the
// OperationCancelled produced by the 5ms timed wait as a shutdown signal and exit
// permanently, leaving the pool empty after a short idle period.
TEST(TestCoroutinesPool, WorkStealingSurvivesIdle) {
  struct Job {
    int cnt = 0;
  };

  folly::CPUThreadPoolExecutor executor(4);

  CoroutinesPool<Job>::Config config;
  config.set_enable_work_stealing(true);
  CoroutinesPool<Job> pool(config, &executor);

  SCOPE_EXIT { pool.stopAndJoin(); };

  int n = 64;

  std::atomic<int> sum = 0;
  pool.start([&sum](Job job) -> CoTask<void> {
    sum += job.cnt;
    co_return;
  });

  // let all workers idle for much longer than the 5ms timed wait of the stealing loop.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  for (auto i = 0; i < n; ++i) {
    pool.enqueueSync(Job{1});
  }

  // poll with a deadline instead of waiting on the latch, so the test fails instead of hanging
  // if the workers have exited and the jobs are never processed.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (sum.load() < n && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_EQ(sum, n) << "jobs are not processed: idle workers have exited";
}

#ifdef NDEBUG
// Release only: the pool logs a handler exception at DFATAL, which aborts debug builds.
TEST(TestCoroutinesPool, HandlerThrows) {
  enum class Job { Normal, ThrowInTask, ThrowBeforeTask };

  folly::CPUThreadPoolExecutor executor(4);

  std::atomic<int> thrown = 0;
  std::atomic<int> done = 0;

  CoroutinesPool<Job>::Config config;
  config.set_coroutines_num(2);
  CoroutinesPool<Job> pool(config, &executor);

  SCOPE_EXIT { pool.stopAndJoin(); };

  auto task = [&](Job job) -> CoTask<void> {
    if (job == Job::ThrowInTask) {
      ++thrown;
      throw std::runtime_error("injected");
    }
    ++done;
    co_return;
  };
  pool.start([&](Job job) {
    if (job == Job::ThrowBeforeTask) {
      ++thrown;
      throw std::runtime_error("injected");
    }
    return task(job);
  });

  // poll with a deadline, so the test fails instead of hanging if the workers have exited.
  auto waitFor = [](const std::atomic<int> &value, int expected) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (value.load() < expected && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  };

  // one failing job of each kind per worker, then normal jobs.
  for (auto i = 0; i < 2; ++i) {
    pool.enqueueSync(Job::ThrowInTask);
    pool.enqueueSync(Job::ThrowBeforeTask);
  }
  waitFor(thrown, 4);
  ASSERT_EQ(thrown, 4) << "jobs are not processed: workers have exited";

  int n = 64;
  for (auto i = 0; i < n; ++i) {
    pool.enqueueSync(Job::Normal);
  }
  waitFor(done, n);
  ASSERT_EQ(done, n) << "jobs are not processed: workers have exited";
}
#endif

}  // namespace
}  // namespace hf3fs::test
