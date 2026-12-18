#include <folly/Benchmark.h>
#include <folly/ExceptionWrapper.h>
#include <folly/SocketAddress.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/FutureUtil.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Promise.h>
#include <folly/experimental/coro/Task.h>
#include <folly/experimental/coro/UnboundedQueue.h>
#include <folly/experimental/coro/WithCancellation.h>
#include <folly/init/Init.h>
#include <folly/io/async/AsyncServerSocket.h>
#include <folly/io/coro/ServerSocket.h>
#include <folly/io/coro/Transport.h>
#include <gflags/gflags.h>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace folly;
using namespace folly::coro;

DEFINE_bool(response, true, "with response or not");
constexpr auto MsgSize = 32u;

class Server {
 public:
  Server(size_t thread_num, size_t target)
      : executor_(thread_num, std::make_shared<NamedThreadFactory>("ServerPool")),
        socket_(AsyncServerSocket::newSocket(executor_.getEventBase()), std::nullopt, 16),
        target_(target) {
    listen().scheduleOn(&executor_).start();
  }

  SocketAddress address() const { return socket_.getAsyncServerSocket()->getAddress(); }
  void stop() { cancel_source_.requestCancellation(); }
  void join() { return executor_.join(); }
  void wait() {
    blockingWait([this]() -> Task<void> { co_await baton_; }().scheduleOn(&executor_));
  }

 protected:
  Task<> listen() {
    try {
      while (true) {
        auto conn = co_await co_withCancellation(cancel_source_.getToken(), socket_.accept());
        echo(std::move(conn)).scheduleOn(&executor_).start();
      }
    } catch (OperationCancelled &) {
    }
  }

  Task<> echo(std::unique_ptr<Transport> conn) {
    std::array<uint8_t, 1024> buff;
    while (true) {
      auto read_bytes = co_await conn->read(MutableByteRange(buff), 0ms);
      if (read_bytes > 0) {
        if (FLAGS_response) {
          co_await conn->write(ByteRange(buff.data(), buff.data() + read_bytes));
        }
        if ((bytes_ += read_bytes) == target_) {
          baton_.post();
        }
      } else if (read_bytes == 0) {
        break;
      } else {
        fmt::print("{} error {}\n", conn->getPeerAddress().describe(), read_bytes);
        break;
      }
    }
  }

 private:
  IOThreadPoolExecutor executor_;
  ServerSocket socket_;
  CancellationSource cancel_source_;

  std::atomic<size_t> bytes_{};
  std::atomic<size_t> target_{};
  coro::Baton baton_;
};

class Client {
 public:
  Client(size_t thread_num, const SocketAddress &addr)
      : thread_num_(thread_num),
        addr_(addr),
        executor_(thread_num, std::make_shared<NamedThreadFactory>("ClientPool")) {}

  void request(size_t times) {
    auto times_per_thread = times / thread_num_;
    auto extra = times % thread_num_;
    std::vector<coro::Task<void>> futures;
    for (auto i = 0ul; i < thread_num_; ++i) {
      auto num = times_per_thread + (i < extra);
      if (num) {
        auto [promise, future] = coro::makePromiseContract<void>();
        request_task(num, std::move(promise)).scheduleOn(&executor_).start();
        futures.emplace_back(coro::toTask(std::move(future)));
      }
    }
    coro::blockingWait(coro::collectAllRange(std::move(futures)));
  }

  void join() { return executor_.join(); }

 protected:
  Task<> request_task(size_t iters, coro::Promise<void> promise) {
    auto conn = co_await Transport::newConnectedSocket(executor_.getEventBase(), addr_, 0ms);

    std::array<uint8_t, MsgSize> buff;
    for (auto i = 0ul; i < iters; ++i) {
      co_await conn.write(folly::ByteRange(buff));
      if (FLAGS_response) {
        auto remain = MsgSize;
        while (remain) {
          auto r = co_await conn.read(MutableByteRange(buff), 0s);
          if (r > 0) {
            remain -= r;
          } else {
            fmt::print("error {}\n", r);
          }
        }
      }
    }
    promise.setValue();
  }

 private:
  size_t thread_num_;
  const SocketAddress addr_;
  IOThreadPoolExecutor executor_;
};

void run_echo(size_t iters, size_t server_thread_num, size_t client_thread_num) {
  std::unique_ptr<Server> server;
  std::unique_ptr<Client> client;
  BENCHMARK_SUSPEND {
    server = std::make_unique<Server>(server_thread_num, iters * MsgSize);
    client = std::make_unique<Client>(client_thread_num, server->address());
  }

  client->request(iters);
  server->wait();

  BENCHMARK_SUSPEND {
    server->stop();
    server->join();
  }
}

BENCHMARK_NAMED_PARAM(run_echo, 1S1C, 1, 1)
BENCHMARK_NAMED_PARAM(run_echo, 2S2C, 2, 2)
BENCHMARK_NAMED_PARAM(run_echo, 4S4C, 4, 4)
BENCHMARK_NAMED_PARAM(run_echo, 4S8C, 4, 8)
BENCHMARK_NAMED_PARAM(run_echo, 8S8C, 8, 8)

int main(int argc, char *argv[]) {
  folly::init(&argc, &argv, true);
  folly::runBenchmarks();
  return 0;
}
