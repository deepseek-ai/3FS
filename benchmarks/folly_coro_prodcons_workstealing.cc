#include <folly/Benchmark.h>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/BoundedQueue.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Task.h>
#include <folly/init/Init.h>

#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Duration.h"
#include "common/utils/MagicEnum.hpp"

DEFINE_bool(manual_run, false, "");
DEFINE_string(manual_method, "prod_and_cons", "");
DEFINE_uint64(manual_runners, 8, "");
DEFINE_uint64(manual_threads, 8, "");
DEFINE_string(manual_executor_strategy, "SHARED_QUEUE", "");
DEFINE_bool(verbose, false, "");
DEFINE_uint64(iters_per_thread, 131072, "");

typedef folly::coro::BoundedQueue<std::string, false, false> BoundedQueueMPMC;

folly::coro::Task<int> producer(BoundedQueueMPMC &queue, uint64_t iters) {
  for (uint64_t i = 0; i < iters; i++) {
    co_await queue.enqueue(std::to_string(i));
  }
  co_return 0;
}

folly::coro::Task<int> consumer(BoundedQueueMPMC &queue, uint64_t iters) {
  for (uint64_t i = 0; i < iters; i++) {
    co_await queue.dequeue();
  }
  co_return 0;
}

folly::coro::Task<int> ping(BoundedQueueMPMC &tx, BoundedQueueMPMC &rx, uint64_t iters) {
  auto a = folly::Random::rand32();
  auto b = folly::Random::rand32();
  for (uint64_t i = 0; i < iters; i++) {
    co_await tx.enqueue(std::to_string(a));
    co_await tx.enqueue(std::to_string(b));

    a = std::stoul(co_await rx.dequeue());
    b = std::stoul(co_await rx.dequeue());
  }
  co_return 0;
}

folly::coro::Task<int> pong(BoundedQueueMPMC &rx, BoundedQueueMPMC &tx, uint64_t iters) {
  for (uint64_t i = 0; i < iters; i++) {
    auto a = std::stoul(co_await rx.dequeue());
    auto b = std::stoul(co_await rx.dequeue());

    co_await tx.enqueue(std::to_string(b));
    co_await tx.enqueue(std::to_string(a + b));
  }
  co_return 0;
}

void RunProducersAndConsumers(uint64_t iters,
                              uint64_t numRunner,
                              uint64_t numThreads,
                              std::string_view executorStrategy) {
  if (!FLAGS_manual_run) {
    iters = std::max(1UL, numThreads * FLAGS_iters_per_thread / numRunner);
  }

  if (FLAGS_verbose) {
    fmt::print("iters {} numRunner {} numThreads {} strategy {}\n", iters, numRunner, numThreads, executorStrategy);
  }

  uint64_t qcap = 10;
  std::vector<std::unique_ptr<BoundedQueueMPMC>> queues;
  for (uint64_t i = 0; i < numThreads; ++i) {
    queues.push_back(std::make_unique<BoundedQueueMPMC>(qcap));
  }

  auto strategy = magic_enum::enum_cast<hf3fs::CPUExecutorGroup::ExecutorStrategy>(executorStrategy);
  hf3fs::CPUExecutorGroup executor(numThreads, "Exec", *strategy);

  std::vector<folly::SemiFuture<int>> tasks;

  for (uint64_t n = 0; n < numRunner; n++) {
    tasks.push_back(producer(*queues[n % numThreads], iters).scheduleOn(&executor.pickNext()).start());
  }

  for (uint64_t n = 0; n < numRunner; n++) {
    tasks.push_back(consumer(*queues[n % numThreads], iters).scheduleOn(&executor.pickNext()).start());
  }

  folly::coro::blockingWait([&]() -> folly::coro::Task<void> {
    auto collectTask = folly::coro::collectAllRange(std::move(tasks));
    co_await std::move(collectTask);
  }());
}

void RunPingPong(uint64_t iters, uint64_t numRunner, uint64_t numThreads, std::string_view executorStrategy) {
  if (!FLAGS_manual_run) {
    iters = std::max(1UL, numThreads * FLAGS_iters_per_thread / numRunner);
  }

  if (FLAGS_verbose) {
    fmt::print("PingPong iters {} numRunner {} numThreads {} strategy {}\n",
               iters,
               numRunner,
               numThreads,
               executorStrategy);
  }

  std::vector<std::unique_ptr<BoundedQueueMPMC>> queues;
  for (uint64_t i = 0; i < numRunner; ++i) {
    queues.push_back(std::make_unique<BoundedQueueMPMC>(2));
    queues.push_back(std::make_unique<BoundedQueueMPMC>(2));
  }

  auto strategy = magic_enum::enum_cast<hf3fs::CPUExecutorGroup::ExecutorStrategy>(executorStrategy);
  hf3fs::CPUExecutorGroup executor(numThreads, "Exec", *strategy);

  std::vector<folly::SemiFuture<int>> tasks;

  for (uint64_t n = 0; n < numRunner; n++) {
    auto &tx = *queues[2 * n];
    auto &rx = *queues[2 * n + 1];
    tasks.push_back(ping(tx, rx, iters).scheduleOn(&executor.pickNext()).start());
  }

  for (uint64_t n = 0; n < numRunner; n++) {
    auto &rx = *queues[2 * n];
    auto &tx = *queues[2 * n + 1];
    tasks.push_back(pong(rx, tx, iters).scheduleOn(&executor.pickNext()).start());
  }

  folly::coro::blockingWait([&]() -> folly::coro::Task<void> {
    auto collectTask = folly::coro::collectAllRange(std::move(tasks));
    co_await std::move(collectTask);
  }());
}

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 1R1T_SHARED_QUEUE, 1, 1, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 1R1T_SHARED_NOTHING, 1, 1, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 1R1T_WORK_STEALING, 1, 1, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 1R1T_ROUND_ROBIN, 1, 1, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 8R8T_SHARED_QUEUE, 8, 8, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 8R8T_SHARED_NOTHING, 8, 8, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 8R8T_WORK_STEALING, 8, 8, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 8R8T_ROUND_ROBIN, 8, 8, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 64R8T_SHARED_QUEUE, 64, 8, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 64R8T_SHARED_NOTHING, 64, 8, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 64R8T_WORK_STEALING, 64, 8, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 64R8T_ROUND_ROBIN, 64, 8, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 4096R8T_SHARED_QUEUE, 4096, 8, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 4096R8T_SHARED_NOTHING, 4096, 8, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 4096R8T_WORK_STEALING, 4096, 8, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumers, 4096R8T_ROUND_ROBIN, 4096, 8, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunPingPong, 1R1T_SHARED_QUEUE, 1, 1, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 1R1T_SHARED_NOTHING, 1, 1, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 1R1T_WORK_STEALING, 1, 1, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 1R1T_ROUND_ROBIN, 1, 1, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunPingPong, 8R8T_SHARED_QUEUE, 8, 8, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 8R8T_SHARED_NOTHING, 8, 8, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 8R8T_WORK_STEALING, 8, 8, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 8R8T_ROUND_ROBIN, 8, 8, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunPingPong, 64R8T_SHARED_QUEUE, 64, 8, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 64R8T_SHARED_NOTHING, 64, 8, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 64R8T_WORK_STEALING, 64, 8, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 64R8T_ROUND_ROBIN, 64, 8, "ROUND_ROBIN");

BENCHMARK_NAMED_PARAM(RunPingPong, 4096R8T_SHARED_QUEUE, 4096, 8, "SHARED_QUEUE");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 4096R8T_SHARED_NOTHING, 4096, 8, "SHARED_NOTHING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 4096R8T_WORK_STEALING, 4096, 8, "WORK_STEALING");
BENCHMARK_RELATIVE_NAMED_PARAM(RunPingPong, 4096R8T_ROUND_ROBIN, 4096, 8, "ROUND_ROBIN");

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  if (FLAGS_manual_run) {
    for (;;) {
      auto start = std::chrono::steady_clock::now();
      auto iters = FLAGS_manual_threads * FLAGS_iters_per_thread / FLAGS_manual_runners;
      if (FLAGS_manual_method == "prod_and_cons") {
        RunProducersAndConsumers(iters, FLAGS_manual_runners, FLAGS_manual_threads, FLAGS_manual_executor_strategy);
      } else if (FLAGS_manual_method == "ping_pong") {
        RunPingPong(iters, FLAGS_manual_runners, FLAGS_manual_threads, FLAGS_manual_executor_strategy);
      } else {
        fmt::print(stderr, "Unknown method: {}\n", FLAGS_manual_method);
        exit(1);
      }
      auto duration = hf3fs::Duration(std::chrono::steady_clock::now() - start);
      fmt::print("{} Iters {} Runners {} Threads {} {} Duration {}\n",
                 FLAGS_manual_method,
                 iters,
                 FLAGS_manual_runners,
                 FLAGS_manual_threads,
                 FLAGS_manual_executor_strategy,
                 duration);
    }
  } else {
    folly::runBenchmarks();
  }

  return 0;
}
