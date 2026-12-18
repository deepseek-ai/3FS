#include <folly/Benchmark.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/BoundedQueue.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Task.h>
#include <folly/init/Init.h>

typedef folly::coro::BoundedQueue<std::string, false, false> BoundedQueueMPMC;

folly::coro::Task<int64_t> producer(BoundedQueueMPMC &queue, unsigned id, int64_t iters) {
  int64_t s = 0;
  (void)id;

  // fmt::print("producer {} started\n", id);

  for (int64_t i = 0; i < iters; i++) {
    s -= i;
    co_await queue.enqueue(std::to_string(i));
    // fmt::print("p{} + {}\n", id, i);
  }

  co_return s;
}

folly::coro::Task<int64_t> consumer(BoundedQueueMPMC &queue, unsigned id, int64_t iters) {
  int64_t s = 0;
  (void)id;

  // fmt::print("consumer {} started\n", id);

  for (int64_t i = 0; i < iters; i++) {
    auto str = co_await queue.dequeue();
    auto n = std::stoi(str);
    // fmt::print("c{} - {}\n", id, n);
    s += n;
  }

  co_return s;
}

void RunProducersAndConsumers(unsigned iters, unsigned numProd, unsigned numCons) {
  iters = std::max({iters, numProd, numCons});
  unsigned qcap = std::max(1U, std::min(iters / (numProd * 2), 1000U));
  unsigned itersPerProd = iters / numProd;
  unsigned itersPerCons = iters / numCons;
  BoundedQueueMPMC queue(qcap);
  std::vector<folly::coro::Task<int64_t>> tasks;

  // fmt::print("queue capacity {}\n", qcap);
  // fmt::print("{} itersPerProd x {} numProd\n", itersPerProd, numProd);
  // fmt::print("{} itersPerCons x {} numCons\n", itersPerCons, numCons);

  // fmt::print("create {} producers\n", numProd);

  for (unsigned n = 0; n < numProd; n++)
    tasks.push_back(producer(queue, n, std::min(iters - itersPerProd * n, itersPerProd)));

  // fmt::print("create {} consumers\n", numCons);

  for (unsigned n = 0; n < numCons; n++)
    tasks.push_back(consumer(queue, n, std::min(iters - itersPerCons * n, itersPerCons)));

  folly::coro::blockingWait([&]() -> folly::coro::Task<void> {
    auto collectTask = folly::coro::collectAllRange(std::move(tasks));
    std::vector<int64_t> results = co_await std::move(collectTask);

    int64_t sum = 0;
    for (int64_t r : results) sum += r;

    if (sum != 0) fmt::print("error: non-zero sum {}", sum);

    co_return;
  }());
  // }().scheduleOn(folly::getGlobalCPUExecutor().get()));
}

void RunProducersAndConsumersParallel(unsigned iters, unsigned numProd, unsigned numCons) {
  iters = std::max({iters, numProd, numCons});
  unsigned qcap = std::max(1U, std::min(iters / (numProd * 2), 1000U));
  unsigned itersPerProd = iters / numProd;
  unsigned itersPerCons = iters / numCons;
  BoundedQueueMPMC queue(qcap);
  std::vector<folly::coro::Task<int64_t>> producers;
  std::vector<folly::coro::Task<int64_t>> consumers;

  // fmt::print("queue capacity {}\n", qcap);
  // fmt::print("{} itersPerProd x {} numProd\n", itersPerProd, numProd);
  // fmt::print("{} itersPerCons x {} numCons\n", itersPerCons, numCons);

  // fmt::print("create {} producers\n", numProd);

  for (unsigned n = 0; n < numProd; n++)
    producers.push_back(producer(queue, n, std::min(iters - itersPerProd * n, itersPerProd)));

  // fmt::print("create {} consumers\n", numCons);

  for (unsigned n = 0; n < numCons; n++)
    consumers.push_back(consumer(queue, n, std::min(iters - itersPerCons * n, itersPerCons)));

  std::vector<std::thread> threads;

  for (auto workers : {&producers, &consumers}) {
    threads.emplace_back([workers]() {
      folly::coro::blockingWait([workers]() -> folly::coro::Task<void> {
        auto collectTask = folly::coro::collectAllRange(std::move(*workers));
        std::vector<int64_t> results = co_await std::move(collectTask);
        co_return;
      }());
    });
  }

  for (auto &t : threads) t.join();
}

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 1P1C, 1, 1)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 1P1C, 1, 1)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 1P4C, 1, 4)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 1P4C, 1, 4)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 1P8C, 1, 8)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 1P8C, 1, 8)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 1P16C, 1, 16)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 1P16C, 1, 16)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 4P1C, 4, 1)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 4P1C, 4, 1)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 8P1C, 8, 1)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 8P1C, 8, 1)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 16P1C, 16, 1)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 16P1C, 16, 1)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 2P2C, 2, 2)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 2P2C, 2, 2)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 4P4C, 4, 4)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 4P4C, 4, 4)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 8P8C, 8, 8)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 8P8C, 8, 8)

BENCHMARK_NAMED_PARAM(RunProducersAndConsumers, 16P16C, 16, 16)
BENCHMARK_RELATIVE_NAMED_PARAM(RunProducersAndConsumersParallel, 16P16C, 16, 16)

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  folly::runBenchmarks();
  return 0;
}
