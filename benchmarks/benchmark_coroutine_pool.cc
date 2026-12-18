#include <array>
#include <folly/Benchmark.h>
#include <folly/BenchmarkUtil.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/futures/Future.h>
#include <folly/init/Init.h>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/CoroutinesPool.h"

struct Task {
  std::array<uint8_t, 128> data;
};

void CoroutinePool(unsigned iters, uint32_t threads, uint32_t prod, uint32_t cons) {
  hf3fs::CPUExecutorGroup exec(threads, "test");
  hf3fs::CoroutinesPoolBase::Config config;
  config.set_queue_size(2048);
  config.set_coroutines_num(cons);
  hf3fs::CoroutinesPool<Task> pool(config);
  pool.start(
      [&](Task task) -> hf3fs::CoTask<void> {
        folly::doNotOptimizeAway(task);
        co_await folly::coro::co_reschedule_on_current_executor;
      },
      exec);

  auto f = [&]() -> hf3fs::CoTask<void> {
    for (size_t i = 0; i * prod < iters; i++) {
      Task task;
      folly::doNotOptimizeAway(task);
      co_await pool.enqueue(task);
    }
  };
  std::vector<folly::SemiFuture<hf3fs::Void>> tasks;
  for (size_t i = 0; i < prod; i++) {
    tasks.push_back(f().scheduleOn(&exec.pickNext()).start());
  }
  for (auto &task : tasks) {
    task.wait();
  }
  pool.stopAndJoin();
}

BENCHMARK_NAMED_PARAM(CoroutinePool, 8th_1_32, 8, 1, 32)
BENCHMARK_NAMED_PARAM(CoroutinePool, 8th_1_64, 8, 1, 64)
BENCHMARK_NAMED_PARAM(CoroutinePool, 8th_1_128, 8, 1, 128)
BENCHMARK_NAMED_PARAM(CoroutinePool, 8th_4_32, 8, 4, 32)
BENCHMARK_NAMED_PARAM(CoroutinePool, 8th_4_64, 8, 4, 64)
BENCHMARK_NAMED_PARAM(CoroutinePool, 8th_4_128, 8, 4, 128)
BENCHMARK_NAMED_PARAM(CoroutinePool, 16th_1_32, 16, 1, 32)
BENCHMARK_NAMED_PARAM(CoroutinePool, 16th_1_64, 16, 1, 64)
BENCHMARK_NAMED_PARAM(CoroutinePool, 16th_1_128, 16, 1, 128)
BENCHMARK_NAMED_PARAM(CoroutinePool, 16th_4_32, 16, 4, 32)
BENCHMARK_NAMED_PARAM(CoroutinePool, 16th_4_64, 16, 4, 64)
BENCHMARK_NAMED_PARAM(CoroutinePool, 16th_4_128, 16, 4, 128)
BENCHMARK_NAMED_PARAM(CoroutinePool, 32th_1_32, 32, 1, 32)
BENCHMARK_NAMED_PARAM(CoroutinePool, 32th_1_64, 32, 1, 64)
BENCHMARK_NAMED_PARAM(CoroutinePool, 32th_1_128, 32, 1, 128)
BENCHMARK_NAMED_PARAM(CoroutinePool, 32th_4_32, 32, 4, 32)
BENCHMARK_NAMED_PARAM(CoroutinePool, 32th_4_64, 32, 4, 64)
BENCHMARK_NAMED_PARAM(CoroutinePool, 32th_4_128, 32, 4, 128)

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  folly::runBenchmarks();
  return 0;
}
