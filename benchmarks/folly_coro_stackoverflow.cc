#include <folly/Benchmark.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Task.h>
#include <folly/init/Init.h>
#include <folly/logging/xlog.h>

folly::coro::Task<void> sync_complete() { co_return; }

folly::coro::Task<void> loop_sync_complete(int iters) {
  for (int i = 0; i < iters; ++i) {
    co_await sync_complete();
  }
}

BENCHMARK(run_loop, iters) {
  folly::coro::blockingWait(
      folly::coro::co_invoke([&]() -> folly::coro::Task<void> { co_await loop_sync_complete(iters); }));
}

int main(int argc, char **argv) {
  folly::init(&argc, &argv, true);
  folly::runBenchmarks();
  return 0;
}
