#include <algorithm>
#include <array>
#include <atomic>
#include <bits/types/struct_iovec.h>
#include <boost/thread/barrier.hpp>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fmt/core.h>
#include <folly/IPAddress.h>
#include <folly/IPAddressV4.h>
#include <folly/Random.h>
#include <folly/Range.h>
#include <folly/ScopeGuard.h>
#include <folly/SocketAddress.h>
#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/detail/Types.h>
#include <folly/hash/Checksum.h>
#include <folly/io/async/AsyncServerSocket.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/coro/ServerSocket.h>
#include <folly/io/coro/Transport.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/xlog.h>
#include <folly/net/NetworkSocket.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <infiniband/verbs.h>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <pthread.h>
#include <queue>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

#include "SetupIB.h"
#include "common/net/Client.h"
#include "common/net/EventLoop.h"
#include "common/net/MessageHeader.h"
#include "common/net/Network.h"
#include "common/net/Server.h"
#include "common/net/Transport.h"
#include "common/net/WriteItem.h"
#include "common/net/ib/IBConnect.h"
#include "common/net/ib/IBConnectService.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/ClientContext.h"
#include "common/serde/Echo.h"
#include "common/utils/Address.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net::test {

// DEFINE_uint32(gid_index, 0, "RoCE gid index.");
DEFINE_bool(ib_wait_fd, true, "IBSocket wait on fd instead of busy polling.");
DEFINE_uint64(ib_bench_mb, (4 << 10), "IBSocket benchmark send data size (mb).");
DEFINE_uint32(ib_bench_buf_kb, 0, "IBSocket benchmark send buf size");
DEFINE_uint32(ib_bench_buf_cnt, 0, "IBSocket benchmark send buf cnt");
DEFINE_uint64(ib_pingpong_loops, 10000, "IBSocket pingpong loops.");
DEFINE_uint64(ib_pingpong_size, 64, "IBSocket pingpong msg size (bytes).");
DEFINE_uint64(ib_rdma_iters, 500, "IBSocket RDMA test iters.");
DEFINE_int32(qp_timeout, 14, "QP timeout exponent (LAT = 4.096us * 2^N).");
DEFINE_int32(qp_retry_cnt, 7, "QP retry count.");
DEFINE_int32(qp_retry_rounds, 3, "Number of measurement rounds.");

struct TestUtils {
  static void requireCleanup(bool completed, const char *description) {
    if (!completed) {
      ADD_FAILURE() << description;
      XLOGF(FATAL, "{}", description);
    }
  }

  static IBSocket::Config testCfg() {
    IBSocket::Config cfg;
    cfg.set_retry_cnt(0);
    cfg.set_buf_size(512);
    cfg.set_send_buf_cnt(32);
    cfg.set_buf_ack_batch(4);
    cfg.set_buf_signal_batch(4);
    cfg.set_max_rdma_wr(7);
    cfg.set_max_rdma_wr_per_post(5);
    cfg.set_max_sge(3);
    // Tests poll from their own busy loops, which is not the event loop's periodic
    // polling; polls that close the notification pipeline gap are expected there.
    // Tests that exercise stall detection enable it explicitly.
    cfg.set_cq_notification_stall_polls(0);
    return cfg;
  }

  static std::vector<std::jthread> poll(std::vector<IBSocket *> sockets, std::atomic<bool> &stop) {
    std::vector<std::jthread> threads;
    threads.reserve(sockets.size());
    for (auto socket : sockets) {
      threads.emplace_back([&stop, socket]() {
        while (!stop) {
          TestUtils::wait(*socket, 0, 100ms);
        }
      });
    }
    return threads;
  }

  static Result<Socket::Events> wait(IBSocket &socket, Socket::Events events, std::chrono::milliseconds timeout) {
    while (true) {
      if (FLAGS_ib_wait_fd && timeout.count() != 0) {
        pollfd fd{
            .fd = socket.fd(),
            .events = POLL_IN,
            .revents = 0,
        };
        int ret = ::poll(&fd, 1, timeout.count());
        if (ret < 0 || (ret == 0 && timeout.count())) {
          return makeError(RPCCode::kTimeout, fmt::format("poll ret is {}", ret));
        }
      }

      auto result = socket.poll(0);
      if (result.hasError()) {
        return makeError(std::move(result.error()));
      }
      if (events == 0 || (result.value() & events) != 0) {
        return result.value();
      }
    }
  }

  static Result<Void> send(IBSocket &socket, folly::ByteRange buf, bool poll = true) {
    while (!buf.empty()) {
      // try send first
      auto sendResult = socket.send(buf);
      RETURN_ON_ERROR(sendResult);
      buf.advance(sendResult.value());

      if (buf.empty()) {
        break;
      }

      // wait writable
      if (poll) {
        auto waitResult = wait(socket, Socket::kEventWritableFlag, 1000ms);
        RETURN_ON_ERROR(waitResult);
      }
    }

    return socket.flush();
  }

  static Result<Void> send(IBSocket &socket, iovec *iovs, int iovCnts, bool poll) {
    for (int i = 0; i < iovCnts; i++) {
      auto result = send(socket, folly::ByteRange((uint8_t *)iovs[i].iov_base, iovs[i].iov_len), poll);
      RETURN_ON_ERROR(result);
    }

    return Void{};
  }

  static Result<Void> recv(IBSocket &socket, folly::MutableByteRange buf, bool poll = true) {
    if (buf.empty()) {
      return Void{};
    }
    while (true) {
      auto recvResult = socket.recv(buf);
      RETURN_ON_ERROR(recvResult);
      buf.advance(recvResult.value());

      if (buf.empty()) {
        break;
      }
      // wait readable
      if (poll) {
        auto waitResult = wait(socket, Socket::kEventReadableFlag, 1000ms);
        RETURN_ON_ERROR(waitResult);
      }
    }

    return Void{};
  }
};

TEST(TestIBSocketConfig, CQNotificationStallPollsDefaultAndRoundTrip) {
  IBSocket::Config config;
  EXPECT_EQ(config.cq_notification_stall_polls(), 3);
  EXPECT_TRUE(config.toToml().contains("cq_notification_stall_polls"));
  for (auto [text, value] : std::vector<std::pair<const char *, uint32_t>>{{"0", 0}, {"2", 2}, {"8", 8}}) {
    IBSocket::Config parsed;
    ASSERT_OK(parsed.update(toml::parse(fmt::format("cq_notification_stall_polls = {}", text)), false));
    EXPECT_EQ(parsed.cq_notification_stall_polls(), value);
    IBSocket::Config restored;
    ASSERT_OK(restored.update(parsed.toToml(), false));
    EXPECT_EQ(restored.cq_notification_stall_polls(), parsed.cq_notification_stall_polls());
  }
  // One poll alone is insufficient evidence. Negative literals are not rejected:
  // the config framework narrows them into unsigned items, which disables recovery.
  EXPECT_FALSE(config.update(toml::parse("cq_notification_stall_polls = 1"), false));
}

class TestMsg {
 public:
  static Result<Void> send(IBSocket &socket, size_t bytes, bool poll = true) {
    TestMsg msg;
    msg.bytes_ = bytes;
    msg.data_.resize(bytes);
    for (size_t i = 0; i < bytes; i++) {
      msg.data_[i] = (uint8_t)folly::Random::rand32();
    }
    msg.crc32c_ = folly::crc32c(msg.data_.data(), msg.data_.size(), 0);

    iovec iovs[] = {
        {.iov_base = &msg.bytes_, .iov_len = sizeof(msg.bytes_)},
        {.iov_base = &msg.crc32c_, .iov_len = sizeof(msg.crc32c_)},
        {.iov_base = msg.data_.data(), .iov_len = msg.data_.size()},
    };

    return TestUtils::send(socket, iovs, sizeof(iovs) / sizeof(iovs[0]), poll);
  }

  static Result<Void> recv(IBSocket &socket, bool poll = true) {
    TestMsg msg;
    auto result =
        TestUtils::recv(socket,
                        folly::MutableByteRange((uint8_t *)&msg.bytes_, sizeof(msg.bytes_) + sizeof(msg.crc32c_)),
                        poll);
    RETURN_ON_ERROR(result);
    msg.data_.resize(msg.bytes_);
    result = TestUtils::recv(socket, folly::MutableByteRange(msg.data_.data(), msg.data_.size()), poll);
    RETURN_ON_ERROR(result);

    uint32_t crc32c = folly::crc32c(msg.data_.data(), msg.data_.size(), 0);
    EXPECT_EQ(msg.crc32c_, crc32c);
    if (msg.crc32c_ != crc32c) {
      return makeError(StatusCode::kDataCorruption);
    }
    return Void{};
  }

 private:
  uint32_t bytes_ = 0;
  uint32_t crc32c_ = 0;
  std::vector<uint8_t> data_;
};

class TestIBSocket : public SetupIB {
 public:
  // RDMA setup can exceed 100ms on busy CI runners. Tests that exercise a
  // connection deadline should pass it explicitly.
  static constexpr auto kConnectTimeout = 5s;

  auto &group() { return *server_.groups().front(); }
  const auto &group() const { return *server_.groups().front(); }
  Address serverAddr() const { return group().addressList().front(); }

  void SetUp() override {
    ASSERT_TRUE(server_.setup());
    auto accept = [&](auto socket) { accepted_.lock()->push(std::move(socket)); };
    auto service = std::make_shared<IBConnectService>(serverConfig_.groups(0).io_worker().ibsocket(), accept, []() {
      return 5_s;
    });
    group().addSerdeService(std::move(service), Address::Type::TCP);
    ASSERT_TRUE(server_.start());
    client_.start();
  }

  void TearDown() override {
    client_.stopAndJoin();
    server_.stopAndJoin();
  }

  CoTryTask<std::pair<std::unique_ptr<IBSocket>, std::unique_ptr<IBSocket>>> connect(
      IBSocket::Config &cfg,
      std::chrono::milliseconds timeout = kConnectTimeout) {
    // cfg.set_gid_index(FLAGS_gid_index);
    auto addr = serverAddr();
    Address tcpAddr(addr.ip, addr.port, Address::TCP);
    auto ctx = client_.serdeCtx(tcpAddr);

    auto clientSocket = std::make_unique<IBSocket>(cfg);
    auto result = co_await clientSocket->connect(ctx, Duration{timeout}, ibRuntime_);
    CO_RETURN_ON_ERROR(result);

    auto queue = accepted_.lock();
    EXPECT_EQ(queue->size(), 1);
    auto serverSocket = std::move(queue->front());
    queue->pop();
    queue.unlock();

    EXPECT_FALSE(serverSocket->check().hasError());
    EXPECT_FALSE(clientSocket->check().hasError());

    auto serverReady = TestUtils::wait(*serverSocket, Socket::kEventWritableFlag, 500ms);
    auto clientReady = TestUtils::wait(*clientSocket, Socket::kEventWritableFlag, 500ms);
    EXPECT_FALSE(serverReady.hasError()) << serverReady.error().describe();
    EXPECT_FALSE(clientReady.hasError()) << serverReady.error().describe();
    CO_RETURN_ON_ERROR(serverReady);
    CO_RETURN_ON_ERROR(clientReady);

    co_return std::pair(std::move(serverSocket), std::move(clientSocket));
  }

  Result<std::pair<std::unique_ptr<IBSocket>, std::unique_ptr<IBSocket>>> connectSync(
      IBSocket::Config &cfg,
      std::chrono::milliseconds timeout = kConnectTimeout) {
    return folly::coro::blockingWait(connect(cfg, timeout));
  }

 protected:
  Client::Config clientConfig_;
  Client client_{clientConfig_};

  Server::Config serverConfig_;
  bool initServerConfig = [this] {
    serverConfig_.groups(0).set_network_type(Address::TCP);
    serverConfig_.groups(0).listener().set_reuse_port(true);
    // Same busy-poll caveat as testCfg(); stall detection is enabled per test.
    serverConfig_.groups(0).io_worker().ibsocket().set_cq_notification_stall_polls(0);
    return true;
  }();
  Server server_{serverConfig_};
  IBSocketRuntime ibRuntime_;
  folly::Synchronized<std::queue<std::unique_ptr<IBSocket>>, std::mutex> accepted_;
};

TEST_F(TestIBSocket, InvalidConfig) {
  auto dev = IBDevice::get(0);
  ASSERT_NE(dev, nullptr);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    IBSocket::Config cfg;
    cfg.set_max_rd_atomic(dev->attr().max_qp_rd_atom + 1);

    auto result = co_await connect(cfg);
    CO_ASSERT_ERROR(result, StatusCode::kInvalidConfig);
  }());
}

TEST_F(TestIBSocket, ConnectFailure) {
  server_.stopAndJoin();
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);

  auto begin = RelativeTime::now();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = TestUtils::testCfg();
    auto result = co_await connect(config, 5s);
    CO_ASSERT_ERROR(result, RPCCode::kConnectFailed);
    CO_ASSERT_NE(result.error().message().find("Socket not open"), std::string_view::npos);
    CO_ASSERT_NE(result.error().message().find("Connection refused"), std::string_view::npos);
  }());
  // The TCP negotiation connection returns its third refusal without waiting
  // for the five-second retry budget or the IBSocket connect timeout.
  ASSERT_GE(RelativeTime::now() - begin, 200_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
}

TEST_F(TestIBSocket, RDMARequestReturnsTCPConnectFailure) {
  auto tcpAddr = serverAddr();
  Address rdmaAddr{tcpAddr.ip, tcpAddr.port, Address::RDMA};
  server_.stopAndJoin();
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);

  // Capture the actual socket failure from the inner TCP acquisition. The RDMA
  // request must preserve this status after TCP exhausts its three attempts.
  auto tcpResult = folly::coro::blockingWait(client_.ioWorker().acquireTransport(tcpAddr, 5_s));
  ASSERT_ERROR(tcpResult, RPCCode::kConnectFailed);
  ASSERT_NE(tcpResult.error().message().find("Socket not open"), std::string_view::npos);
  ASSERT_NE(tcpResult.error().message().find("Connection refused"), std::string_view::npos);

  auto ctx = client_.serdeCtx(rdmaAddr);
  serde::echo::Message request;
  request.str = "failed RDMA negotiation";
  UserRequestOptions options;
  options.timeout = 5_s;
  options.sendRetryTimes = 0;

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(serde::echo::Service<>::echo(ctx, request, &options));
  ASSERT_ERROR(result, tcpResult.error().code());
  ASSERT_EQ(result.error().message(), tcpResult.error().message());
  // Exercise the outer RDMA ConnectionManager, unlike direct IBSocket::connect:
  // it must not start another TCP retry batch and consume the request deadline.
  ASSERT_GE(RelativeTime::now() - begin, 200_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_TRUE(client_.ioWorker().addressSuppressed(rdmaAddr));
}

TEST_F(TestIBSocket, Connect) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = TestUtils::testCfg();
    auto result = co_await connect(config);
    CO_ASSERT_OK(result);
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  }());
}

TEST_F(TestIBSocket, PeriodicPollWithoutChannelNotifications) {
  class PollHandler : public EventLoop::EventHandler {
   public:
    explicit PollHandler(IBSocket &socket)
        : socket_(socket) {}

    int fd() const final { return socket_.fd(); }

    void handleEvents(uint32_t events) final {
      EXPECT_EQ(events, 0) << "Only periodic callbacks should drive these sockets";
      auto result = socket_.poll(0);
      EXPECT_FALSE(result.hasError()) << result.error().describe();
      {
        auto lock = std::unique_lock(mutex_);
        failed_ |= events != 0 || result.hasError();
        if (result) {
          readable_ |= (result.value() & Socket::kEventReadableFlag) != 0;
        }
      }
      cv_.notify_all();
    }

    bool waitReadable() {
      auto lock = std::unique_lock(mutex_);
      return cv_.wait_for(lock, 2s, [&] { return readable_ || failed_; }) && readable_ && !failed_;
    }

   private:
    IBSocket &socket_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool readable_ = false;
    bool failed_ = false;
  };

  auto config = TestUtils::testCfg();
  auto sockets = connectSync(config);
  ASSERT_OK(sockets);
  auto eventLoop = EventLoop::create();
  SCOPE_EXIT {
    eventLoop->stopAndJoin();
    IBManager::close(std::move(sockets->first));
    IBManager::close(std::move(sockets->second));
  };
  ASSERT_OK(eventLoop->start("IBPeriodicPoll", 5_ms));
  auto serverPoller = std::make_shared<PollHandler>(*sockets->first);
  auto clientPoller = std::make_shared<PollHandler>(*sockets->second);
  // Suppress channel readability notifications; only the periodic callback may consume CQEs.
  ASSERT_OK(eventLoop->add(serverPoller, EPOLLET, true));
  ASSERT_OK(eventLoop->add(clientPoller, EPOLLET, true));

  for (int direction = 0; direction < 2; ++direction) {
    auto &sender = direction == 0 ? *sockets->second : *sockets->first;
    auto &receiver = direction == 0 ? *sockets->first : *sockets->second;
    auto &poller = direction == 0 ? serverPoller : clientPoller;
    std::array<uint8_t, 32> sent;
    std::iota(sent.begin(), sent.end(), direction * 64);
    auto sendResult = sender.send(folly::ByteRange(sent.data(), sent.size()));
    ASSERT_OK(sendResult);
    ASSERT_EQ(sendResult.value(), sent.size());
    ASSERT_OK(sender.flush());

    ASSERT_TRUE(poller->waitReadable());
    std::array<uint8_t, 32> received;
    auto recvResult = receiver.recv(folly::MutableByteRange(received.data(), received.size()));
    ASSERT_OK(recvResult);
    ASSERT_EQ(recvResult.value(), received.size());
    EXPECT_EQ(received, sent);
  }
}

TEST_F(TestIBSocket, ClientToServer) {
  static constexpr int msgs = 100;

  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);

  std::jthread server([socket = std::move(result->first)]() {
    while (true) {
      auto msg = TestMsg::recv(*socket);
      if (msg.hasError()) {
        ASSERT_ERROR(msg, RPCCode::kSocketClosed);
        break;
      }
    }
  });
  std::jthread client([socket = std::move(result->second)]() mutable {
    for (int i = 0; i < msgs; i++) {
      ASSERT_OK(TestMsg::send(*socket, folly::Random::rand32(4, 2 << 20)));
    }
    IBManager::close(std::move(socket));
  });
}

TEST_F(TestIBSocket, ServerToClient) {
  static constexpr int msgs = 100;

  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);

  std::jthread server([socket = std::move(result->first)]() mutable {
    for (int i = 0; i < msgs; i++) {
      ASSERT_OK(TestMsg::send(*socket, folly::Random::rand32(4, 2 << 20)));
    }
    IBManager::close(std::move(socket));
  });
  std::jthread clntTh([socket = std::move(result->second)]() {
    for ([[maybe_unused]] int i = 0; true; i++) {
      auto msg = TestMsg::recv(*socket);
      if (msg.hasError()) {
        ASSERT_ERROR(msg, RPCCode::kSocketClosed);
        break;
      }
    }
  });
}

TEST_F(TestIBSocket, BIDirection) {
  static constexpr int msgs = 100;

  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);
  SCOPE_EXIT {
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  };

  std::atomic<uint32_t> cnt(0);
  auto send = [&](IBSocket &socket) {
    SCOPE_EXIT { cnt++; };
    for (int i = 0; i < msgs; i++) {
      ASSERT_OK(TestMsg::send(socket, folly::Random::rand32(4, 2 << 20), false));
    }
  };
  auto recv = [&](IBSocket &socket) {
    SCOPE_EXIT { cnt++; };
    for (int i = 0; i < msgs; i++) {
      ASSERT_OK(TestMsg::recv(socket, false));
    }
  };
  auto poll = [&](IBSocket &socket) {
    while (cnt < 4) {
      auto result = socket.poll(0);
      if (result.hasError()) {
        ASSERT_ERROR(result, RPCCode::kSocketClosed);
        break;
      }
    }
  };

  std::jthread server_send([&]() { send(*result->first); });
  std::jthread server_recv([&]() { recv(*result->first); });
  std::jthread server_poll([&]() { poll(*result->first); });
  std::jthread client_send([&]() { send(*result->second); });
  std::jthread client_recv([&]() { recv(*result->second); });
  std::jthread client_poll([&]() { poll(*result->second); });
}

// Consumed recv buffers are reposted in batches right before they are ACKed.  Stream data in both directions
// with slow receivers over send_buf_cnt/buf_ack_batch combinations, including batches above the 32-entry
// pending array: any recv WR shortage turns into an RNR error (rnr_retry is 0) and fails the transfer.
TEST_F(TestIBSocket, BIDirectionAckBatchCombinations) {
  struct Combination {
    uint32_t sendBufCnt;
    uint32_t ackBatch;
  };
  static constexpr Combination kCombinations[] = {
      {1, 1},
      {2, 1},
      {2, 2},
      {8, 3},
      {8, 7},
      {8, 8},
      {32, 1},
      {32, 4},
      {32, 32},
      {48, 33},
      {64, 40},
      {64, 64},
  };
  static constexpr int kMsgs = 64;

  for (auto [sendBufCnt, ackBatch] : kCombinations) {
    SCOPED_TRACE(fmt::format("send_buf_cnt {} buf_ack_batch {}", sendBufCnt, ackBatch));
    auto config = TestUtils::testCfg();
    config.set_send_buf_cnt(sendBufCnt);
    config.set_buf_ack_batch(ackBatch);
    config.set_buf_signal_batch(std::min(sendBufCnt, 4u));
    auto result = connectSync(config);
    ASSERT_OK(result);
    SCOPE_EXIT {
      IBManager::close(std::move(result->first));
      IBManager::close(std::move(result->second));
    };

    std::atomic<uint32_t> done(0);
    auto send = [&](IBSocket &socket) {
      SCOPE_EXIT { done++; };
      for (int i = 0; i < kMsgs; i++) {
        // From sub-buffer messages to messages spanning many 512-byte buffers.
        ASSERT_OK(TestMsg::send(socket, folly::Random::rand32(1, 64 << 10), false));
      }
    };
    auto recv = [&](IBSocket &socket) {
      SCOPE_EXIT { done++; };
      for (int i = 0; i < kMsgs; i++) {
        if (i % 8 == 0) {
          // Hold consumed-but-unposted buffers and the peer's send credits for a while.
          std::this_thread::sleep_for(1ms);
        }
        ASSERT_OK(TestMsg::recv(socket, false));
      }
    };
    auto poll = [&](IBSocket &socket) {
      while (done < 4) {
        ASSERT_OK(socket.poll(0));
      }
    };

    {
      std::jthread serverSend([&]() { send(*result->first); });
      std::jthread serverRecv([&]() { recv(*result->first); });
      std::jthread serverPoll([&]() { poll(*result->first); });
      std::jthread clientSend([&]() { send(*result->second); });
      std::jthread clientRecv([&]() { recv(*result->second); });
      std::jthread clientPoll([&]() { poll(*result->second); });
    }
    ASSERT_EQ(done, 4);
    ASSERT_OK(result->first->check());
    ASSERT_OK(result->second->check());
  }
}

TEST_F(TestIBSocket, BIDirectionFaultInjection) {
  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);
  SCOPE_EXIT {
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  };

  std::atomic<uint32_t> cnt(0);

  auto inject = [&](IBSocket &socket) {
    SCOPE_EXIT { cnt++; };
    folly::coro::blockingWait([&]() -> CoTask<void> {
      // try to inject a error by post a invalid RDMA operation, shouldn't receive corruption message.
      co_await folly::coro::sleep(std::chrono::milliseconds(1000));
      // underlying RDMABuf is deregistered immediately, so remote buffer is invalid
      auto local = RDMABuf::allocate(1024);
      auto remote = RDMABuf::allocate(1024).toRemoteBuf();
      auto batch = socket.rdmaReadBatch();
      batch.add(remote, local);
      auto result = co_await batch.post();
      CO_ASSERT_TRUE(result.hasError());
    }());
  };
  auto send = [&](IBSocket &socket) {
    SCOPE_EXIT { cnt++; };
    while (true) {
      auto result = TestMsg::send(socket, folly::Random::rand32(4, 2 << 20), false);
      if (result.hasError()) {
        ASSERT_ERROR(result, RPCCode::kSocketError);
        break;
      }
    }
  };
  auto recv = [&](IBSocket &socket) {
    SCOPE_EXIT { cnt++; };
    while (true) {
      auto result = TestMsg::recv(socket, false);
      if (result.hasError()) {
        ASSERT_ERROR(result, RPCCode::kSocketError);
        break;
      }
    }
  };
  auto poll = [&](IBSocket &socket) {
    while (cnt < 5) {
      auto result = socket.poll(0);
      if (result.hasError()) {
        bool closed = result.error().code() == RPCCode::kSocketClosed;
        bool error = result.error().code() == RPCCode::kSocketError;
        ASSERT_TRUE(closed || error) << result.error().describe();
        break;
      }
    }
  };

  std::jthread inject_th([&]() { inject(*result->first); });
  std::jthread server_send([&]() { send(*result->first); });
  std::jthread server_recv([&]() { recv(*result->first); });
  std::jthread server_poll([&]() { poll(*result->first); });
  std::jthread client_send([&]() { send(*result->second); });
  std::jthread client_recv([&]() { recv(*result->second); });
  std::jthread client_poll([&]() { poll(*result->second); });
}

TEST_F(TestIBSocket, Benchmark) {
  size_t benchSize = FLAGS_ib_bench_mb * (1ULL << 20);
  auto config = IBSocket::Config();
  if (FLAGS_ib_bench_buf_kb) config.set_buf_size(FLAGS_ib_bench_buf_kb * 1024);
  if (FLAGS_ib_bench_buf_cnt) config.set_send_buf_cnt(FLAGS_ib_bench_buf_cnt);
  auto result = connectSync(config);
  ASSERT_OK(result);

  UtcTime begin = UtcClock::now();
  std::jthread server([benchSize, socket = std::move(result->first)]() {
    std::vector<uint8_t> buf(4 << 20, 0);
    size_t recved = 0;
    while (recved < benchSize) {
      size_t rsize = std::min(buf.size(), benchSize - recved);
      auto result = TestUtils::recv(*socket, folly::MutableByteRange(buf.data(), rsize));
      ASSERT_OK(result);
      recved += rsize;
    }
  });
  std::jthread client([benchSize, socket = std::move(result->second)]() {
    std::vector<uint8_t> buf(4 << 20, 0);
    size_t sended = 0;
    while (sended < benchSize) {
      size_t wsize = std::min(buf.size(), benchSize - sended);
      auto result = TestUtils::send(*socket, folly::ByteRange(buf.data(), wsize));
      ASSERT_OK(result);
      sended += wsize;
    }
  });
  server.join();
  client.join();

  auto dur = UtcClock::now() - begin;
  std::cout << "IBSocket benchmark bandwidth: "
            << ((double)FLAGS_ib_bench_mb / std::chrono::duration_cast<std::chrono::milliseconds>(dur).count() * 1000.0)
            << " MB/s" << std::endl;
}

TEST_F(TestIBSocket, PingPong) {
  size_t kLoops = FLAGS_ib_pingpong_loops;
  size_t kMsgSize = FLAGS_ib_pingpong_size;

  auto config = IBSocket::Config();
  auto result = connectSync(config);
  ASSERT_OK(result);
  UtcTime begin = UtcClock::now();
  std::jthread server([kMsgSize, kLoops, socket = std::move(result->first)]() {
    std::vector<uint8_t> buf(kMsgSize, 0);
    for (size_t i = 0; i < kLoops; i++) {
      ASSERT_OK(TestUtils::recv(*socket, folly::MutableByteRange(buf.data(), kMsgSize)));
      ASSERT_OK(TestUtils::send(*socket, folly::ByteRange(buf.data(), kMsgSize)));
    }
  });
  std::jthread client([kMsgSize, kLoops, socket = std::move(result->second)]() {
    std::vector<uint8_t> buf(kMsgSize, 0);
    for (size_t i = 0; i < kLoops; i++) {
      ASSERT_OK(TestUtils::send(*socket, folly::ByteRange(buf.data(), kMsgSize)));
      ASSERT_OK(TestUtils::recv(*socket, folly::MutableByteRange(buf.data(), kMsgSize)));
    }
  });
  server.join();
  client.join();

  auto dur = UtcClock::now() - begin;
  std::cout << "IBSocket pingpong latency: "
            << std::chrono::duration_cast<std::chrono::nanoseconds>(dur).count() / 1000.0 / kLoops << "us" << std::endl;
}

TEST_F(TestIBSocket, RemoteReadOnlyRegistrationRejectsWrites) {
  auto config = TestUtils::testCfg();
  auto connected = connectSync(config);
  ASSERT_OK(connected);
  SCOPE_EXIT {
    IBManager::close(std::move(connected->first));
    IBManager::close(std::move(connected->second));
  };
  auto source = RDMABuf::allocate(4096, RDMABuf::kRemoteReadFlags);
  auto local = RDMABuf::allocate(4096);
  ASSERT_TRUE(source);
  ASSERT_TRUE(local);
  std::memset(source.ptr(), 0x5a, source.size());
  std::atomic<bool> stop = false;
  auto pollers = TestUtils::poll({connected->first.get(), connected->second.get()}, stop);
  SCOPE_EXIT { stop = true; };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await connected->first->rdmaRead(source.toRemoteBuf(), local));
    EXPECT_EQ(std::memcmp(source.ptr(), local.ptr(), source.size()), 0);
    std::memset(local.ptr(), 0xa5, local.size());
    CO_ASSERT_FALSE(co_await connected->first->rdmaWrite(source.toRemoteBuf(), local));
    EXPECT_TRUE(std::all_of(source.ptr(), source.ptr() + source.size(), [](uint8_t byte) { return byte == 0x5a; }));
  }());
}

TEST_F(TestIBSocket, RDMAWrite) {
  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);
  SCOPE_EXIT {
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  };

  std::atomic<bool> stop = false;
  auto jthreads = TestUtils::poll({result->first.get(), result->second.get()}, stop);

  folly::coro::blockingWait([&, &socket = *result->first]() -> CoTask<void> {
    auto pool = RDMABufPool::create(4 << 10, 10);
    for (size_t i = 0; i < FLAGS_ib_rdma_iters; i++) {
      XLOGF_IF(INFO, i % 100 == 0, "Run {}", i);
      // RDMABufPool
      auto src = co_await pool->allocate();
      auto dst = co_await pool->allocate();
      CO_ASSERT_TRUE(src);
      CO_ASSERT_TRUE(dst);

      for (size_t i = 0; i < src.size(); i++) {
        ((uint8_t *)src.ptr())[i] = folly::Random::rand32();
      }
      auto crc32c = folly::crc32c((uint8_t *)src.ptr(), src.size());

      auto dstRemote = dst.toRemoteBuf();
      CO_ASSERT_TRUE(dstRemote);

      auto result = co_await socket.rdmaWrite(dstRemote, src);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(folly::crc32c((uint8_t *)dst.ptr(), dst.size()), crc32c);
    }

    auto remotePool = RDMABufPool::create(4096 * 16, -1);
    auto localPool = RDMABufPool::create(4096, -1);
    for (size_t i = 0; i < FLAGS_ib_rdma_iters; i++) {
      XLOGF_IF(INFO, i % 100 == 0, "Run {}", i);
      std::vector<RDMABuf> remotes;
      std::vector<RDMABuf> locals;
      auto batch = socket.rdmaWriteBatch();
      int numReqs = folly::Random::rand32(1, 64);
      for (int i = 0; i < numReqs; i++) {
        size_t total = 0;
        int numLocalBufs = folly::Random::rand32(1, 16);
        for (int j = 0; j < numLocalBufs; j++) {
          auto size = folly::Random::rand32(4, 4096);
          auto local = co_await localPool->allocate();
          local = local.first(size);
          CO_ASSERT_TRUE(local);
          locals.push_back(local);
          total += size;
        }
        auto remote = co_await remotePool->allocate();
        remote = remote.first(total);
        CO_ASSERT_TRUE(remote);
        remotes.push_back(remote);

        batch.add(remote.toRemoteBuf(), std::span(locals).last(numLocalBufs));
      }

      auto crc32c = 0;
      for (auto buf : locals) {
        for (size_t i = 0; i < buf.size(); i++) {
          ((uint8_t *)buf.ptr())[i] = folly::Random::rand32();
        }
        crc32c = folly::crc32c((uint8_t *)buf.ptr(), buf.size(), crc32c);
      }

      auto result = co_await batch.post();
      CO_ASSERT_OK(result);

      auto crc32cOut = 0;
      for (auto buf : remotes) {
        crc32cOut = folly::crc32c((uint8_t *)buf.ptr(), buf.size(), crc32cOut);
      }
      CO_ASSERT_EQ(crc32c, crc32cOut);
    }

    stop = true;
  }());
}

TEST_F(TestIBSocket, RDMARead) {
  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);
  SCOPE_EXIT {
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  };

  std::atomic<bool> stop = false;
  auto jthreads = TestUtils::poll({result->first.get(), result->second.get()}, stop);

  folly::coro::blockingWait([&, &socket = *result->first]() -> CoTask<void> {
    auto pool = RDMABufPool::create(4 << 10, 10);
    for (size_t i = 0; i < FLAGS_ib_rdma_iters; i++) {
      XLOGF_IF(INFO, i % 100 == 0, "Run {}", i);
      // RDMABufPool
      auto src = co_await pool->allocate();
      auto dst = co_await pool->allocate();
      CO_ASSERT_TRUE(src);
      CO_ASSERT_TRUE(dst);

      for (size_t i = 0; i < src.size(); i++) {
        ((uint8_t *)src.ptr())[i] = folly::Random::rand32();
      }
      auto crc32c = folly::crc32c((uint8_t *)src.ptr(), src.size());

      auto srcRemote = src.toRemoteBuf();
      CO_ASSERT_TRUE(srcRemote);

      auto result = co_await socket.rdmaRead(srcRemote, dst);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(folly::crc32c((uint8_t *)dst.ptr(), dst.size()), crc32c);
    }

    auto remotePool = RDMABufPool::create(4096 * 16, -1);
    auto localPool = RDMABufPool::create(4096, -1);
    for (size_t i = 0; i < FLAGS_ib_rdma_iters; i++) {
      XLOGF_IF(INFO, i % 100 == 0, "Run {}", i);
      std::vector<RDMABuf> remotes;
      std::vector<RDMABuf> locals;
      auto batch = socket.rdmaReadBatch();
      int numReqs = folly::Random::rand32(1, 64);
      for (int i = 0; i < numReqs; i++) {
        size_t total = 0;
        int numLocalBufs = folly::Random::rand32(1, 16);
        for (int j = 0; j < numLocalBufs; j++) {
          auto size = folly::Random::rand32(4, 4 << 10);
          auto local = co_await localPool->allocate();
          local = local.first(size);
          CO_ASSERT_TRUE(local);
          locals.push_back(local);
          total += size;
        }
        auto remote = co_await remotePool->allocate();
        remote = remote.first(total);
        CO_ASSERT_TRUE(remote);
        remotes.push_back(remote);

        batch.add(remote.toRemoteBuf(), std::span(locals).last(numLocalBufs));
      }

      auto crc32c = 0;
      for (auto buf : remotes) {
        for (size_t i = 0; i < buf.size(); i++) {
          ((uint8_t *)buf.ptr())[i] = folly::Random::rand32();
        }
        crc32c = folly::crc32c((uint8_t *)buf.ptr(), buf.size(), crc32c);
      }

      auto result = co_await batch.post();
      CO_ASSERT_OK(result);

      auto crc32cOut = 0;
      for (auto buf : locals) {
        crc32cOut = folly::crc32c((uint8_t *)buf.ptr(), buf.size(), crc32cOut);
      }
      CO_ASSERT_EQ(crc32c, crc32cOut);
    }

    stop = true;
  }());
}

TEST_F(TestIBSocket, RemoteClosed) {
  auto config = IBSocket::Config();
  auto result = connectSync(config);
  ASSERT_OK(result);

  boost::barrier barrier(2);
  std::jthread server([socket = std::move(result->first)]() mutable {
    ASSERT_OK(TestMsg::send(*socket, 4 << 20));
    IBManager::close(std::move(socket));
  });
  std::jthread client([socket = std::move(result->second)]() mutable {
    ASSERT_OK(TestMsg::recv(*socket));
    ASSERT_ERROR(TestMsg::recv(*socket), RPCCode::kSocketClosed);
    ASSERT_ERROR(TestMsg::send(*socket, 1 << 20), RPCCode::kSocketClosed);
    ASSERT_ERROR(TestMsg::send(*socket, 1 << 20), RPCCode::kSocketClosed);
    IBManager::close(std::move(socket));
  });
}

TEST_F(TestIBSocket, RDMAFailure) {
  auto config = TestUtils::testCfg();
  auto result = connectSync(config);
  ASSERT_OK(result);
  SCOPE_EXIT {
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  };

  // connection is OK
  {
    auto &client = *result->first;
    auto deadline = RelativeTime::now() + 5_s;
    while (RelativeTime::now() < deadline) {
      ASSERT_OK(client.check());
      auto result = client.poll(0);
      ASSERT_OK(result);
    }
  }

  // post invalid RDMA request on server side to make
  std::atomic<bool> stop = false;
  auto jthreads = TestUtils::poll({result->second.get()}, stop);
  folly::coro::blockingWait([&, &server = *result->second]() -> CoTask<void> {
    // post RDMA with invalid rkey
    // underlying RDMABuf is deregistered immediately, so remote buffer is invalid
    auto local = RDMABuf::allocate(1024);
    auto remote = RDMABuf::allocate(1024).toRemoteBuf();
    for (int i = 0; i < 2; i++) {
      auto batch = server.rdmaWriteBatch();
      batch.add(remote, local);
      batch.add(remote, local);
      batch.add(remote, local);
      batch.add(remote, local);
      auto result = co_await batch.post();
      CO_ASSERT_TRUE(result.hasError());
      std::cout << result.error().describe() << std::endl;
    }
    stop = true;
  }());

  // connection is broken, send check message on client side
  auto &client = *result->first;
  auto deadline = RelativeTime::now() + 10_s;
  auto error = false;
  while (RelativeTime::now() < deadline) {
    ASSERT_OK(client.check());
    auto result = client.poll(0);
    if (result.hasError()) {
      error = true;
      fmt::print("{}\n", result.error());
      break;
    } else {
      fmt::print(".");
    }
    std::this_thread::sleep_for(1_s);
  }
  ASSERT_TRUE(error) << "client side doesn't get error after send check message";
}

TEST_F(TestIBSocket, QPRetryTimeout) {
  uint8_t timeout = (uint8_t)FLAGS_qp_timeout;
  uint8_t retry_cnt = (uint8_t)FLAGS_qp_retry_cnt;
  int rounds = FLAGS_qp_retry_rounds;
  double lat_ms = 4.096 * (1ULL << timeout) / 1000.0;
  double expected_ms = lat_ms * (retry_cnt + 1);

  fmt::print("\n=== QP Retry Timeout Test ===\n");
  fmt::print("timeout={}, retry_cnt={}, rounds={}\n", timeout, retry_cnt, rounds);
  fmt::print("LAT ≈ {:.1f}ms, expected ≈ {:.0f}ms (LAT × {})\n\n", lat_ms, expected_ms, retry_cnt + 1);

  std::vector<double> elapsed;
  for (int r = 0; r < rounds; r++) {
    auto config = IBSocket::Config();
    config.set_timeout(timeout);
    config.set_retry_cnt(retry_cnt);

    auto result = connectSync(config);
    ASSERT_OK(result);
    SCOPE_EXIT {
      IBManager::close(std::move(result->first));
      IBManager::close(std::move(result->second));
    };

    // Start background polling on client side.
    std::atomic<bool> stop = false;
    auto pollThreads = TestUtils::poll({result->first.get()}, stop);

    // Allocate a buffer on server, get its remote address for client to write to.
    // Must keep the server buffer alive until after the RDMA write fails.
    auto serverBuf = RDMABuf::allocate(4096);
    auto serverRemote = serverBuf.toRemoteBuf();
    ASSERT_TRUE(serverRemote);

    // Force server QP to ERROR (simulate remote crash).
    result->second->forceQpError();

    // Post an RDMA write from client to server — this will trigger QP retries.
    auto t0 = std::chrono::steady_clock::now();
    folly::coro::blockingWait([&, &client = *result->first]() -> CoTask<void> {
      auto local = RDMABuf::allocate(4096);
      auto result = co_await client.rdmaWrite(serverRemote, local);
      CO_ASSERT_TRUE(result.hasError());
    }());
    auto t =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count() / 1000.0;
    elapsed.push_back(t);

    stop = true;
    fmt::print("  round {}: {:.2f}ms, expected {:.0f}ms (×{:.1f})\n", r, t, expected_ms, t / expected_ms);
  }

  double avg = std::accumulate(elapsed.begin(), elapsed.end(), 0.0) / elapsed.size();
  fmt::print("\n  avg: {:.2f}ms, expected: {:.0f}ms, ratio: {:.1f}x\n", avg, expected_ms, avg / expected_ms);
}

TEST_F(TestIBSocket, RDMAPostTimeout) {
  // Use a huge hardware retry timeout (4.096us * 2^20 ≈ 4.3s per attempt, 8 attempts ≈ 34s)
  // so that only the software post timeout (IBSocketManager's 200ms sweep) can break the
  // stuck RDMA write within the test's time budget.
  auto config = IBSocket::Config();
  config.set_timeout(20);
  config.set_retry_cnt(7);

  auto result = connectSync(config);
  ASSERT_OK(result);
  SCOPE_EXIT {
    IBManager::close(std::move(result->first));
    IBManager::close(std::move(result->second));
  };

  std::atomic<bool> stop = false;
  auto pollThreads = TestUtils::poll({result->first.get()}, stop);

  // Must keep the peer buffer alive until after the RDMA write fails.
  auto peerBuf = RDMABuf::allocate(4096);
  auto peerRemote = peerBuf.toRemoteBuf();
  ASSERT_TRUE(peerRemote);

  // 1. a successful post with a timeout set: registers and unregisters without firing.
  folly::coro::blockingWait([&, &socket = *result->first]() -> CoTask<void> {
    auto local = RDMABuf::allocate(4096);
    auto batch = socket.rdmaWriteBatch();
    CO_ASSERT_OK(batch.add(peerRemote, local));
    CO_ASSERT_OK(co_await batch.post(30_s));
  }());

  // 2. force the peer QP to ERROR (simulate remote crash), the next RDMA write hangs in
  // hardware retries; the software post timeout must force the local QP to ERROR and fail
  // the post in ~1s + sweep granularity, far below the ~34s hardware retry timeout.
  result->second->forceQpError();

  auto t0 = std::chrono::steady_clock::now();
  folly::coro::blockingWait([&, &socket = *result->first]() -> CoTask<void> {
    auto local = RDMABuf::allocate(4096);
    auto batch = socket.rdmaWriteBatch();
    CO_ASSERT_OK(batch.add(peerRemote, local));
    auto postResult = co_await batch.post(1_s);
    CO_ASSERT_TRUE(postResult.hasError());
  }());
  auto elapsed = std::chrono::steady_clock::now() - t0;
  fmt::print("RDMA post failed after {}ms\n", std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
  ASSERT_GE(elapsed, std::chrono::milliseconds(900));
  ASSERT_LT(elapsed, std::chrono::seconds(5));

  stop = true;
}

class TestIBSocketCompletionFailure : public TestIBSocket {
 public:
  enum class Fault { GetEventError, GetEventInterrupted, NoEvents, NotifyError, PollError };

  void completePendingPost(Fault fault, bool repeatGetEventError = false) {
    auto config = TestUtils::testCfg();
    const bool notificationStall = fault == Fault::NoEvents;
    const size_t numPosts = repeatGetEventError || notificationStall ? 2 : 1;
    if (numPosts == 2) {
      config.set_max_rdma_wr_per_post(1);
    }
    // connectSync returns the server socket first; its watchdog uses the server's local config.
    auto &serverSocketConfig = serverConfig_.groups(0).io_worker().ibsocket();
    if (notificationStall) {
      serverSocketConfig.set_cq_notification_stall_polls(3);
    }
    auto sockets = connectSync(config);
    ASSERT_OK(sockets);
    SCOPE_EXIT {
      IBManager::close(std::move(sockets->first));
      IBManager::close(std::move(sockets->second));
    };
    auto &socket = *sockets->first;
    auto *category = folly::LoggerDB::get().getCategory("");
    auto handlers = category->getHandlers();
    SCOPE_EXIT { category->replaceHandlers(std::move(handlers)); };
    auto logs = std::make_shared<EventErrorLogHandler>(socket.describe());
    category->addHandler(logs);

    auto remote = RDMABuf::allocate(4096 * numPosts);
    auto local = RDMABuf::allocate(4096 * numPosts);
    ASSERT_TRUE(remote);
    ASSERT_TRUE(local);
    auto batch = socket.rdmaWriteBatch();
    for (size_t i = 0; i < numPosts; ++i) {
      ASSERT_OK(batch.add(remote.toRemoteBuf().subrange(i * 4096, 4096), local.subrange(i * 4096, 4096)));
    }

    Injection injection{fault};
    auto *previous = std::exchange(injection_, &injection);
    SCOPE_EXIT { injection_ = previous; };
    folly::CPUThreadPoolExecutor executor(1);
    auto future = batch.post(30_s).scheduleOn(&executor).start();
    SCOPE_EXIT {
      if (!future.isReady()) {
        // Preserve the genuine completions already removed from the hardware CQ, even
        // when an assertion fails before the injected poll path has delivered them.
        while (!injection.completions.empty()) {
          auto wc = injection.completions.front();
          injection.completions.pop_front();
          if (wc.status == IBV_WC_SUCCESS) {
            IBSocket::Events events = 0;
            socket.wcSuccess(wc, events);
          } else {
            socket.wcError(wc);
          }
        }
        socket.forceQpError();
        auto drained = waitUntil(
            [&] {
              socket.poll(0);
              return future.isReady();
            },
            5_s);
        TestUtils::requireCleanup(drained, "Unable to drain CQ failure test; refusing to free live WR contexts");
      }
    };

    // Capture real terminal WCs without notifying the post coroutines yet. This makes
    // the notification-error / completion-ready ordering deterministic on every NIC.
    size_t capturedTerminals = 0;
    ASSERT_TRUE(waitUntil(
        [&] {
          std::array<ibv_wc, 16> completions;
          int count = ibv_poll_cq(socket.cq_.get(), completions.size(), completions.data());
          EXPECT_GE(count, 0);
          for (int i = 0; i < count; ++i) {
            injection.completions.push_back(completions[i]);
            capturedTerminals += IBSocket::WRId(completions[i].wr_id).type() == IBSocket::WRType::RDMA_LAST;
          }
          return capturedTerminals == numPosts;
        },
        2_s));
    ASSERT_FALSE(future.isReady());
    ASSERT_EQ(socket.timedPosts_.lock()->posts.size(), numPosts);
    pollfd fd{.fd = socket.fd(), .events = POLLIN, .revents = 0};
    ASSERT_EQ(::poll(&fd, 1, 2000), 1) << "The completed WR must also have generated a real channel event";

    if (repeatGetEventError) {
      ASSERT_EQ(fault, Fault::GetEventError);
      IBSocket::Events events = 0;
      ibv_wc closeCompletion{.wr_id = IBSocket::WRId::close(), .status = IBV_WC_SUCCESS};
      ASSERT_EQ(socket.wcSuccess(closeCompletion, events), 0);
      ASSERT_EQ(socket.state_.load(), IBSocket::State::CLOSE);
      // Force must upgrade even CLOSE to ERROR. This earlier ERROR must neither
      // suppress the first channel diagnostic nor prevent completion draining.
      ASSERT_EQ(socket.forceQpError(), 0);
      ASSERT_EQ(socket.state_.load(), IBSocket::State::ERROR);
      injection.terminalBudget = 1;
    }
    if (notificationStall) {
      // Two earlier productive fallback polls; this poll supplies the third using
      // real RDMA terminal WCs, with another completion held back until after ERR.
      EXPECT_FALSE(socket.cqNotificationWatchdog_.observe(3, false, true, true));
      EXPECT_FALSE(socket.cqNotificationWatchdog_.observe(3, false, true, true));
      injection.terminalBudget = 1;
    }
    auto result = socket.pollWith(operations(), 0);
    if (fault == Fault::GetEventInterrupted) {
      ASSERT_OK(result);
      EXPECT_GE(injection.eventCalls, 3);  // EINTR, at least one actual event, EAGAIN.
      EXPECT_GT(injection.eventsRead, 0);
      EXPECT_TRUE(injection.eventQueueDrained);
    } else {
      ASSERT_ERROR(result, RPCCode::kSocketError);
    }
    EXPECT_GE(injection.pollCalls, 2);
    EXPECT_EQ(injection.notifyCalls, 1);
    EXPECT_EQ(injection.terminalCompletions, 1);
    if (repeatGetEventError) {
      EXPECT_EQ(injection.eventCalls, 1);
      EXPECT_EQ(logs->count(), 1);
      ASSERT_FALSE(future.isReady());
      ASSERT_FALSE(injection.completions.empty());

      // The same broken channel is retried on the next poll, while another genuine
      // terminal WC becomes visible. Neither logging nor draining depends on ERROR.
      injection.terminalBudget = 1;
      ASSERT_ERROR(socket.pollWith(operations()), RPCCode::kSocketError);
      EXPECT_EQ(injection.eventCalls, 2);
      EXPECT_GE(injection.pollCalls, 4);
      EXPECT_EQ(injection.notifyCalls, 2);
      EXPECT_EQ(injection.terminalCompletions, 2);
      EXPECT_EQ(logs->count(), 1);
    }
    if (notificationStall) {
      EXPECT_TRUE(socket.cqNotificationStalled());
      ASSERT_ERROR(socket.check(), RPCCode::kSocketError);
      ibv_qp_attr attr{};
      ibv_qp_init_attr initAttr{};
      ASSERT_EQ(ibv_query_qp(socket.qp_.get(), &attr, IBV_QP_STATE, &initAttr), 0);
      EXPECT_EQ(attr.qp_state, IBV_QPS_ERR);
      ASSERT_FALSE(future.isReady());
      ASSERT_FALSE(injection.completions.empty());
      // Disabling the watchdog must not stop draining a connection it already retired.
      serverSocketConfig.set_cq_notification_stall_polls(0);
      injection.terminalBudget = 1;
      ASSERT_ERROR(socket.pollWith(operations()), RPCCode::kSocketError);
      EXPECT_EQ(injection.terminalCompletions, 2);
      EXPECT_EQ(logs->count(), 0);  // EAGAIN is not a channel-read failure.
    }
    EXPECT_TRUE(injection.completions.empty());
    ASSERT_TRUE(waitUntil([&] { return future.isReady(); }, 2_s));
    ASSERT_TRUE(future.hasValue());
    // A notification failure changes socket health, not an already completed WR's result.
    ASSERT_OK(future.value());
    EXPECT_TRUE(socket.timedPosts_.lock()->posts.empty());
    EXPECT_EQ(socket.rdmaSem_.getAvailableTokens(), config.max_rdma_wr());
  }

  void propagatePollError() {
    auto config = TestUtils::testCfg();
    auto sockets = connectSync(config);
    ASSERT_OK(sockets);
    SCOPE_EXIT {
      IBManager::close(std::move(sockets->first));
      IBManager::close(std::move(sockets->second));
    };
    Injection injection{Fault::PollError};
    auto *previous = std::exchange(injection_, &injection);
    SCOPE_EXIT { injection_ = previous; };
    auto &socket = *sockets->first;
    ASSERT_ERROR(socket.pollWith(operations()), RPCCode::kSocketError);
    EXPECT_GE(injection.pollCalls, 1);
    EXPECT_EQ(socket.state_.load(), IBSocket::State::ERROR);
    ASSERT_ERROR(socket.check(), RPCCode::kSocketError);
  }

  void rejectNewOperationsWithoutPolling() {
    auto config = TestUtils::testCfg();
    auto sockets = connectSync(config);
    ASSERT_OK(sockets);
    SCOPE_EXIT {
      IBManager::close(std::move(sockets->first));
      IBManager::close(std::move(sockets->second));
    };
    auto &socket = *sockets->first;
    auto remote = RDMABuf::allocate(4096);
    auto local = RDMABuf::allocate(4096);
    ASSERT_TRUE(remote);
    ASSERT_TRUE(local);
    socket.forceQpError();
    ASSERT_ERROR(socket.check(), RPCCode::kSocketError);

    // Successful close completions may already be queued when the timeout wins.
    // They must not weaken ERROR into CLOSE before new operations check the state.
    IBSocket::Events events = 0;
    ibv_wc closeCompletion{.wr_id = IBSocket::WRId::close(), .status = IBV_WC_SUCCESS};
    EXPECT_EQ(socket.wcSuccess(closeCompletion, events), 0);
    EXPECT_EQ(socket.state_.load(), IBSocket::State::ERROR);
    EXPECT_EQ(socket.onImmData(IBSocket::ImmData::close(), events), 0);
    EXPECT_EQ(socket.state_.load(), IBSocket::State::ERROR);

    folly::CPUThreadPoolExecutor executor(1);
    for (auto opcode : {IBV_WR_RDMA_READ, IBV_WR_RDMA_WRITE}) {
      SCOPED_TRACE(opcode == IBV_WR_RDMA_READ ? "Read" : "Write");
      auto batch = opcode == IBV_WR_RDMA_READ ? socket.rdmaReadBatch() : socket.rdmaWriteBatch();
      ASSERT_OK(batch.add(remote.toRemoteBuf(), local));
      auto future = batch.post(30_s).scheduleOn(&executor).start();
      SCOPE_EXIT {
        if (!future.isReady()) {
          socket.forceQpError();
          auto drained = waitUntil(
              [&] {
                socket.poll(0);
                return future.isReady();
              },
              5_s);
          TestUtils::requireCleanup(drained, "Unable to drain forced-error test; refusing to free live WR contexts");
        }
      };
      // No CQ polling is permitted on the successful test path after forceQpError().
      ASSERT_TRUE(waitUntil([&] { return future.isReady(); }, 2_s));
      ASSERT_TRUE(future.hasValue());
      ASSERT_ERROR(future.value(), RPCCode::kSocketError);
      EXPECT_TRUE(socket.timedPosts_.lock()->posts.empty());
      EXPECT_EQ(socket.rdmaSem_.getAvailableTokens(), config.max_rdma_wr());
    }
  }

  void closeForcedSocketWithoutQP() {
    auto config = TestUtils::testCfg();
    folly::CPUThreadPoolExecutor executor(1);
    for (auto initialState : {IBSocket::State::INIT, IBSocket::State::CONNECTING}) {
      SCOPED_TRACE(initialState == IBSocket::State::INIT ? "Fresh socket" : "Late connection completion");
      IBSocket socket(config);
      socket.state_ = initialState;
      socket.forceQpError();
      ASSERT_ERROR(socket.check(), RPCCode::kSocketError);
      if (initialState == IBSocket::State::CONNECTING) {
        IBSocket::Events events = 0;
        ibv_wc completion{.wr_id = IBSocket::WRId::send(1), .status = IBV_WC_SUCCESS};
        EXPECT_EQ(socket.wcSuccess(completion, events), 0);
        EXPECT_EQ(socket.state_.load(), IBSocket::State::ERROR);
      }
      auto future = socket.close().scheduleOn(&executor).start();
      SCOPE_EXIT {
        TestUtils::requireCleanup(future.isReady(),
                                  "Forced socket without a QP failed to close within the test deadline");
      };
      ASSERT_TRUE(waitUntil([&] { return future.isReady(); }, 2_s));
      EXPECT_TRUE(future.hasValue());
      ASSERT_ERROR(socket.check(), RPCCode::kSocketError);
    }
  }

 private:
  class EventErrorLogHandler final : public folly::LogHandler {
   public:
    explicit EventErrorLogHandler(const std::string &socketDescription)
        : prefix_(fmt::format("IBSocket {} failed to get comp_channel event, errno ", socketDescription)) {}

    void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
      if (message.getLevel() == folly::LogLevel::CRITICAL && message.getMessage().starts_with(prefix_)) {
        ++count_;
      }
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("ib_cq_event_error_test"); }
    size_t count() const { return count_.load(); }

   private:
    const std::string prefix_;
    std::atomic<size_t> count_ = 0;
  };

  struct Injection {
    Fault fault;
    std::deque<ibv_wc> completions{};
    size_t eventCalls = 0;
    size_t eventsRead = 0;
    bool eventQueueDrained = false;
    size_t pollCalls = 0;
    size_t notifyCalls = 0;
    size_t terminalCompletions = 0;
    size_t terminalBudget = std::numeric_limits<size_t>::max();
  };
  // Only pollWith(operations()) on the invoking test thread uses these callbacks.
  // No shared device context/provider operations are replaced.
  static inline thread_local Injection *injection_ = nullptr;

  static IBSocket::CQOperations operations() {
    return {.getEvent = getEvent, .poll = pollCompletions, .requestNotify = requestNotify};
  }

  static int getEvent(ibv_comp_channel *channel, ibv_cq **cq, void **context) {
    auto &injection = *injection_;
    ++injection.eventCalls;
    if (injection.fault == Fault::GetEventError) {
      errno = EIO;
      return -1;
    }
    if (injection.fault == Fault::NoEvents) {
      errno = EAGAIN;
      return -1;
    }
    if (injection.fault == Fault::GetEventInterrupted && injection.eventCalls == 1) {
      errno = EINTR;
      return -1;
    }
    int result = ibv_get_cq_event(channel, cq, context);
    injection.eventsRead += result == 0;
    injection.eventQueueDrained |= result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    return result;
  }

  static int pollCompletions(ibv_cq *cq, int capacity, ibv_wc *completions) {
    auto &injection = *injection_;
    ++injection.pollCalls;
    if (injection.fault == Fault::PollError) {
      return -EIO;
    }
    if (injection.fault == Fault::NotifyError && injection.pollCalls == 1) {
      return 0;  // The terminal WC becomes visible only in the poll following requestNotify().
    }
    if (injection.terminalBudget == 0) {
      return 0;  // A later pollWith() call exposes the next captured terminal WC.
    }
    if (injection.completions.empty()) {
      return ibv_poll_cq(cq, capacity, completions);
    }
    int count = 0;
    while (count < capacity && !injection.completions.empty() && injection.terminalBudget != 0) {
      auto &wc = completions[count++];
      wc = injection.completions.front();
      injection.completions.pop_front();
      if (IBSocket::WRId(wc.wr_id).type() == IBSocket::WRType::RDMA_LAST) {
        ++injection.terminalCompletions;
        --injection.terminalBudget;
      }
    }
    return count;
  }

  static int requestNotify(ibv_cq *cq, int solicitedOnly) {
    auto &injection = *injection_;
    ++injection.notifyCalls;
    if (injection.fault == Fault::NotifyError) {
      return EIO;
    }
    return ibv_req_notify_cq(cq, solicitedOnly);
  }

  static bool waitUntil(auto &&predicate, Duration timeout) {
    auto deadline = SteadyClock::now() + timeout;
    while (!predicate()) {
      if (SteadyClock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }
};

TEST_F(TestIBSocketCompletionFailure, GetEventErrorStillCompletesPendingRDMA) {
  completePendingPost(Fault::GetEventError);
}

TEST_F(TestIBSocketCompletionFailure, NotificationStallRetiresQPAndPreservesPendingRDMA) {
  completePendingPost(Fault::NoEvents);
}

TEST_F(TestIBSocketCompletionFailure, RepeatedGetEventErrorLogsOnceAndCompletesLaterRDMA) {
  completePendingPost(Fault::GetEventError, true);
}

TEST_F(TestIBSocketCompletionFailure, InterruptedEventReadRetriesAndDrains) {
  completePendingPost(Fault::GetEventInterrupted);
}

TEST_F(TestIBSocketCompletionFailure, NotifyErrorStillPollsAgainAndCompletesPendingRDMA) {
  completePendingPost(Fault::NotifyError);
}

TEST_F(TestIBSocketCompletionFailure, PollErrorPropagatesWithoutCompletion) { propagatePollError(); }

TEST_F(TestIBSocketCompletionFailure, ForceErrorRejectsNewOperationsBeforePolling) {
  rejectNewOperationsWithoutPolling();
}

TEST_F(TestIBSocketCompletionFailure, ForceBeforeQPExistsStillClosesAndKeepsError) { closeForcedSocketWithoutQP(); }

class TestIBSocketPostTimeout : public TestIBSocket, public ::testing::WithParamInterface<ibv_wr_opcode> {
 public:
  void runWithoutNotifications() {
    constexpr size_t kMaxWRs = 4;
    constexpr size_t kWRsPerPost = 2;
    constexpr size_t kTotalWRs = 12;
    constexpr size_t kBufSize = 4096;
    constexpr auto kPostTimeout = 1_s;
    auto config = TestUtils::testCfg();
    config.set_max_rdma_wr(kMaxWRs);
    config.set_max_rdma_wr_per_post(kWRsPerPost);
    // Hardware retries must outlast the software timeout and the bounded test wait.
    config.set_timeout(20);
    config.set_retry_cnt(7);
    auto sockets = connectSync(config);
    ASSERT_OK(sockets);
    SCOPE_EXIT {
      IBManager::close(std::move(sockets->first));
      IBManager::close(std::move(sockets->second));
    };

    auto transport = Transport::create(std::move(sockets->first), client_.ioWorker(), Address::RDMA);
    auto &socket = *transport->ibSocket();
    auto eventLoop = EventLoop::create();
    std::atomic<int64_t> pollIntervalNs{0};
    ASSERT_OK(
        eventLoop->start("IBTimeoutPoll", [&] { return Duration(std::chrono::nanoseconds(pollIntervalNs.load())); }));
    SCOPE_EXIT { eventLoop->stopAndJoin(); };
    // Use the real Transport callback, but never deliver completion-channel readability.
    ASSERT_OK(eventLoop->add(transport, EPOLLET, true));

    auto remote = RDMABuf::allocate(kTotalWRs * kBufSize);
    auto local = RDMABuf::allocate(kTotalWRs * kBufSize);
    ASSERT_TRUE(remote);
    ASSERT_TRUE(local);
    auto remoteBuf = remote.toRemoteBuf();
    ASSERT_TRUE(remoteBuf);
    auto batch = GetParam() == IBV_WR_RDMA_READ ? socket.rdmaReadBatch() : socket.rdmaWriteBatch();
    for (size_t i = 0; i < kTotalWRs; ++i) {
      ASSERT_OK(batch.add(remoteBuf.subrange(i * kBufSize, kBufSize), local.subrange(i * kBufSize, kBufSize)));
    }

    // A dead peer leaves the first two posts in hardware retries; four more posts wait for tokens.
    sockets->second->forceQpError();
    folly::CPUThreadPoolExecutor executor(1);
    auto started = SteadyClock::now();
    auto future = batch.post(kPostTimeout).scheduleOn(&executor).start();
    SCOPE_EXIT {
      // An assertion failure must not destroy buffers/contexts still referenced by WRs.
      // Bypass the path under test only during cleanup, after stopping its CQ poller.
      eventLoop->stopAndJoin();
      if (!future.isReady()) {
        socket.forceQpError();
        auto cleanupDeadline = SteadyClock::now() + 5_s;
        while (!future.isReady() && SteadyClock::now() < cleanupDeadline) {
          socket.poll(0);
          std::this_thread::sleep_for(1ms);
        }
        TestUtils::requireCleanup(future.isReady(),
                                  "Unable to drain RDMA timeout test; refusing to free live WR contexts");
      }
    };

    auto waitUntil = [](auto &&predicate, Duration timeout) {
      auto deadline = SteadyClock::now() + timeout;
      while (!predicate()) {
        if (SteadyClock::now() >= deadline) {
          return false;
        }
        std::this_thread::sleep_for(1ms);
      }
      return true;
    };
    auto pending = [&] {
      std::array<size_t, 3> counts{};  // All timed posts, waiting for tokens, waiting for CQ completion.
      auto posts = socket.timedPosts_.lock();
      counts[0] = posts->posts.size();
      for (const auto &post : posts->posts) {
        if (post.waiter.has_value()) {
          counts[1] += !post.waiter->baton.ready();
        } else {
          counts[2] += !post.baton.ready();
        }
      }
      return counts;
    };

    ASSERT_TRUE(waitUntil([&] { return pending()[0] == kTotalWRs / kWRsPerPost; }, 2_s));
    EXPECT_EQ(pending(), (std::array<size_t, 3>{6, 4, 2}));
    EXPECT_EQ(socket.rdmaSem_.getAvailableTokens(), 0);
    EXPECT_FALSE(future.isReady());

    // Keep periodic polling disabled until the manager has actually forced the local QP to ERR.
    // Merely sleeping past the deadline would not prove that the software timeout ran.
    ASSERT_TRUE(waitUntil(
        [&] {
          if (!socket.closed_.load()) {
            return false;
          }
          ibv_qp_attr attr{};
          ibv_qp_init_attr initAttr{};
          return ibv_query_qp(socket.qp_.get(), &attr, IBV_QP_STATE, &initAttr) == 0 && attr.qp_state == IBV_QPS_ERR;
        },
        3_s));
    EXPECT_GE(SteadyClock::now() - started, kPostTimeout);

    // All completions are still unconsumed. Invalidation must not prevent subsequent CQ polling.
    transport->invalidate(false);
    ASSERT_TRUE(transport->invalidated());
    ASSERT_FALSE(waitUntil([&] { return future.isReady(); }, 30_ms));
    EXPECT_EQ(pending(), (std::array<size_t, 3>{6, 4, 2}));

    pollIntervalNs = Duration(5_ms).count();
    ASSERT_OK(eventLoop->wakeUp());
    ASSERT_TRUE(waitUntil([&] { return future.isReady(); }, 5_s))
        << "Periodic polling failed to drain an invalidated transport's RDMA posts";
    ASSERT_TRUE(future.hasValue());
    EXPECT_TRUE(future.value().hasError());
    EXPECT_TRUE(transport->invalidated());
    EXPECT_EQ(pending(), (std::array<size_t, 3>{0, 0, 0}));
    EXPECT_EQ(socket.rdmaSem_.getAvailableTokens(), kMaxWRs);
  }
};

TEST_P(TestIBSocketPostTimeout, PeriodicPollDrainsTimedOutPostsAfterInvalidation) { runWithoutNotifications(); }

INSTANTIATE_TEST_SUITE_P(ReadAndWrite,
                         TestIBSocketPostTimeout,
                         ::testing::Values(IBV_WR_RDMA_READ, IBV_WR_RDMA_WRITE),
                         [](const ::testing::TestParamInfo<ibv_wr_opcode> &info) {
                           return info.param == IBV_WR_RDMA_READ ? "Read" : "Write";
                         });

class TestIBSocketPartialPost : public TestIBSocket, public ::testing::WithParamInterface<ibv_wr_opcode> {
 public:
  void runPartialPost(size_t acceptedPrefix, bool completePrefix) {
    constexpr size_t kWRs = 3;
    constexpr size_t kBufSize = 4096;
    auto config = TestUtils::testCfg();
    config.set_max_rdma_wr(kWRs);
    config.set_max_rdma_wr_per_post(kWRs);
    config.set_timeout(20);
    config.set_retry_cnt(7);
    auto sockets = connectSync(config);
    ASSERT_OK(sockets);
    SCOPE_EXIT {
      // The healthy peer in the completed-prefix case would otherwise retry its
      // graceful CLOSE against our ERROR QP for the long hardware retry timeout.
      // The later cleanup guard has already consumed all RDMA completions here.
      sockets->first->forceQpError();
      sockets->second->forceQpError();
      IBManager::close(std::move(sockets->first));
      IBManager::close(std::move(sockets->second));
    };
    auto &socket = *sockets->first;

    auto remote = RDMABuf::allocate(kWRs * kBufSize);
    auto local = RDMABuf::allocate(kWRs * kBufSize);
    ASSERT_TRUE(remote);
    ASSERT_TRUE(local);
    std::memset(remote.ptr(), 0xa5, remote.size());
    std::memset(local.ptr(), 0x3c, local.size());
    auto remoteBuf = remote.toRemoteBuf();
    auto rkey = remoteBuf.getRkey(socket.peerInfo_.dev);
    ASSERT_TRUE(rkey.has_value());
    std::array<RDMABuf, kWRs> localBufs;
    std::array<IBSocket::RDMAReq, kWRs> reqs;
    for (size_t i = 0; i < kWRs; ++i) {
      localBufs[i] = local.subrange(i * kBufSize, kBufSize);
      reqs[i] = IBSocket::RDMAReq(remoteBuf.addr() + i * kBufSize, *rkey, i, 1);
    }
    IBSocket::RDMAPostCtx ctx;
    ctx.opcode = GetParam();
    ctx.reqs = reqs;
    ctx.localBufs = localBufs;
    ctx.deadline = SteadyClock::now() + 30_s;

    // Keep the accepted prefix in hardware retries unless this case explicitly
    // completes it before reporting the injected post failure.
    if (acceptedPrefix != 0 && !completePrefix) {
      ASSERT_EQ(sockets->second->forceQpError(), 0);
    }
    ASSERT_TRUE(socket.rdmaSem_.try_wait(kWRs));
    Injection injection{socket, ctx, acceptedPrefix, completePrefix};
    ASSERT_EQ(active_, nullptr);
    active_ = &injection;
    SCOPE_EXIT { active_ = nullptr; };
    folly::ManualExecutor executor;
    auto future = socket.rdmaPost(ctx, postSend).scheduleOn(&executor).start();
    SCOPE_EXIT {
      // Always drain submitted WRs, including when a regression returned before
      // its terminal CQE. The context and both buffers remain alive here.
      executor.drain();
      if (injection.accepted != 0) {
        socket.forceQpError();
      }
      auto deadline = SteadyClock::now() + 5_s;
      while ((!future.isReady() || !injection.drained()) && SteadyClock::now() < deadline) {
        socket.pollWith(IBSocket::CQOperations{.poll = pollCQ});
        executor.drain();
        std::this_thread::sleep_for(1ms);
      }
      TestUtils::requireCleanup(future.isReady() && injection.drained(),
                                "Unable to drain partial-post test; refusing to free live WR contexts");
    };

    executor.drain();
    EXPECT_EQ(injection.accepted, acceptedPrefix);
    EXPECT_EQ(injection.calls, acceptedPrefix == 0 ? 1 : 2);
    if (acceptedPrefix == 0) {
      EXPECT_FALSE(injection.markerPosted);
      ASSERT_TRUE(future.isReady());
      ibv_qp_attr attr{};
      ibv_qp_init_attr initAttr{};
      ASSERT_EQ(ibv_query_qp(socket.qp_.get(), &attr, IBV_QP_STATE, &initAttr), 0);
      EXPECT_EQ(attr.qp_state, IBV_QPS_RTS);
    } else {
      ASSERT_TRUE(injection.markerPosted);
      EXPECT_EQ(socket.rdmaSem_.getAvailableTokens(), 0);
      EXPECT_EQ(socket.timedPosts_.lock()->posts.size(), 1);
      EXPECT_FALSE(ctx.baton.ready());
      EXPECT_FALSE(future.isReady());
      // Running all runnable continuations still cannot release the post before
      // consuming the marker, even if every unsignaled prefix WR already succeeded.
      executor.drain();
      EXPECT_FALSE(future.isReady());

      auto deadline = SteadyClock::now() + 5_s;
      while (!future.isReady() && SteadyClock::now() < deadline) {
        socket.pollWith(IBSocket::CQOperations{.poll = pollCQ});
        executor.drain();
        std::this_thread::sleep_for(1ms);
      }
      ASSERT_TRUE(future.isReady());
      EXPECT_EQ(injection.markerCompletions, 1);
      EXPECT_EQ(injection.prefixCompletions, completePrefix ? 0 : acceptedPrefix);
      if (completePrefix) {
        EXPECT_TRUE(injection.prefixFinished);
        auto *data = GetParam() == IBV_WR_RDMA_READ ? local.ptr() : remote.ptr();
        auto expected = GetParam() == IBV_WR_RDMA_READ ? 0xa5 : 0x3c;
        EXPECT_TRUE(
            std::all_of(data, data + acceptedPrefix * kBufSize, [expected](auto byte) { return byte == expected; }));
      }
    }
    ASSERT_TRUE(future.hasValue());
    ASSERT_ERROR(future.value(), RPCCode::kRDMAPostFailed);
    EXPECT_EQ(socket.rdmaSem_.getAvailableTokens(), kWRs);
    EXPECT_TRUE(socket.timedPosts_.lock()->posts.empty());
  }

 private:
  struct Injection {
    IBSocket &socket;
    IBSocket::RDMAPostCtx &ctx;
    size_t prefix;
    bool completePrefix;
    size_t calls = 0;
    size_t accepted = 0;
    size_t prefixCompletions = 0;
    size_t markerCompletions = 0;
    bool markerPosted = false;
    bool prefixFinished = false;

    bool drained() const {
      if (markerPosted) {
        return markerCompletions == 1;
      }
      return prefixFinished || prefixCompletions == accepted;
    }
  };
  static inline thread_local Injection *active_ = nullptr;

  static int pollCQ(ibv_cq *cq, int count, ibv_wc *wcs) {
    auto &injection = *active_;
    auto ret = ibv_poll_cq(cq, count, wcs);
    for (int i = 0; i < ret; ++i) {
      if (wcs[i].wr_id == IBSocket::WRId::rdma(&injection.ctx, false)) {
        ++injection.prefixCompletions;
        EXPECT_NE(wcs[i].status, IBV_WC_SUCCESS);
      } else if (wcs[i].wr_id == IBSocket::WRId::rdma(&injection.ctx, true)) {
        ++injection.markerCompletions;
        EXPECT_EQ(wcs[i].status, IBV_WC_WR_FLUSH_ERR);
      }
    }
    return ret;
  }

  static int postSend(ibv_qp *qp, ibv_send_wr *first, ibv_send_wr **bad) {
    auto &injection = *active_;
    ++injection.calls;
    EXPECT_EQ(qp, injection.socket.qp_.get());
    if (injection.calls != 1) {
      EXPECT_EQ(injection.calls, 2);
      EXPECT_EQ(first->wr_id, IBSocket::WRId::rdma(&injection.ctx, true));
      EXPECT_EQ(first->opcode, IBV_WR_RDMA_WRITE);
      EXPECT_EQ(first->num_sge, 0);
      EXPECT_EQ(first->next, nullptr);
      EXPECT_TRUE(first->send_flags & IBV_SEND_SIGNALED);
      ibv_qp_attr attr{};
      ibv_qp_init_attr initAttr{};
      EXPECT_EQ(ibv_query_qp(qp, &attr, IBV_QP_STATE, &initAttr), 0);
      EXPECT_EQ(attr.qp_state, IBV_QPS_ERR) << "The drain marker must be posted after entering ERR";
      auto ret = ibv_post_send(qp, first, bad);
      injection.markerPosted = ret == 0;
      return ret;
    }

    auto *rejected = first;
    ibv_send_wr *lastAccepted = nullptr;
    for (size_t i = 0; i < injection.prefix; ++i) {
      XLOGF_IF(FATAL, rejected == nullptr, "Partial-post test prefix exceeds original WR chain");
      EXPECT_FALSE(rejected->send_flags & IBV_SEND_SIGNALED);
      lastAccepted = rejected;
      rejected = rejected->next;
    }
    XLOGF_IF(FATAL, rejected == nullptr, "Partial-post test must reject an original WR");
    if (lastAccepted) {
      lastAccepted->next = nullptr;
      ibv_send_wr *providerBad = nullptr;
      auto ret = ibv_post_send(qp, first, &providerBad);
      lastAccepted->next = rejected;
      XLOGF_IF(FATAL, ret != 0, "Failed to submit partial-post test prefix, errno {}", ret);
      injection.accepted = injection.prefix;
    }

    if (injection.completePrefix) {
      // A fenced, signaled CHECK establishes completion of the preceding RDMA
      // reads/writes without introducing an RDMA_LAST for this context.
      ibv_send_wr barrier{
          .wr_id = IBSocket::WRId::check(),
          .opcode = IBV_WR_RDMA_WRITE,
          .send_flags = IBV_SEND_SIGNALED | IBV_SEND_FENCE,
      };
      injection.socket.checkMsgSended_ = true;
      ibv_send_wr *barrierBad = nullptr;
      auto ret = ibv_post_send(qp, &barrier, &barrierBad);
      XLOGF_IF(FATAL, ret != 0, "Failed to submit partial-post test barrier, errno {}", ret);
      auto deadline = SteadyClock::now() + 2_s;
      while (injection.socket.checkMsgSended_ && SteadyClock::now() < deadline) {
        injection.socket.pollWith(IBSocket::CQOperations{.poll = pollCQ});
        std::this_thread::sleep_for(1ms);
      }
      injection.prefixFinished = !injection.socket.checkMsgSended_;
      EXPECT_TRUE(injection.prefixFinished);
    }
    *bad = rejected;
    return EINVAL;
  }
};

TEST_P(TestIBSocketPartialPost, FirstWRFailureDoesNotPostDrain) { runPartialPost(0, false); }

TEST_P(TestIBSocketPartialPost, PartialPrefixWaitsForDrain) { runPartialPost(1, false); }

TEST_P(TestIBSocketPartialPost, RejectedLastWRWaitsForDrain) { runPartialPost(2, false); }

TEST_P(TestIBSocketPartialPost, CompletedUnsignaledPrefixStillDrains) { runPartialPost(2, true); }

INSTANTIATE_TEST_SUITE_P(ReadAndWrite,
                         TestIBSocketPartialPost,
                         ::testing::Values(IBV_WR_RDMA_READ, IBV_WR_RDMA_WRITE),
                         [](const ::testing::TestParamInfo<ibv_wr_opcode> &info) {
                           return info.param == IBV_WR_RDMA_READ ? "Read" : "Write";
                         });

// Send WRs may be posted only once the QP has reached RTS. The software state is not a
// substitute: CONNECTING spans the whole negotiation with the QP still in INIT, and
// ACCEPTED keeps it in RTR. mlx5 does not reject a post in those states, so a missing
// gate goes unnoticed unless the post itself is observed.
class TestIBSocketSendReady : public TestIBSocket {
 public:
  void failedConnectDoesNotPost() {
    auto config = TestUtils::testCfg();
    // The server admits one connection. It rejects the connect RPC of the next one, after
    // that client has already created its QP and published CONNECTING.
    serverConfig_.groups(0).io_worker().ibsocket().set_max_accepted_connections(1);
    auto sockets = connectSync(config);
    ASSERT_OK(sockets);
    SCOPE_EXIT {
      IBManager::close(std::move(sockets->first));
      IBManager::close(std::move(sockets->second));
    };

    auto socket = std::make_unique<IBSocket>(config);
    ASSERT_ERROR(connectRaw(*socket), RPCCode::kConnectFailed);
    ASSERT_EQ(socket->state_.load(), IBSocket::State::CONNECTING);
    ASSERT_EQ(qpState(*socket), IBV_QPS_INIT);
    EXPECT_FALSE(socket->qpSendReady());

    posts_ = 0;
    EXPECT_FALSE(socket->closeGracefully(countPost));
    EXPECT_EQ(posts_, 0);
    EXPECT_EQ(qpState(*socket), IBV_QPS_INIT);
  }

  void readinessFollowsQPState() {
    auto config = TestUtils::testCfg();
    auto client = std::make_unique<IBSocket>(config);
    ASSERT_OK(connectRaw(*client));
    std::unique_ptr<IBSocket> server;
    {
      auto queue = accepted_.lock();
      ASSERT_EQ(queue->size(), 1);
      server = std::move(queue->front());
      queue->pop();
    }
    SCOPE_EXIT {
      IBManager::close(std::move(server));
      IBManager::close(std::move(client));
    };

    // The client QP is RTS when connect() returns, before the handshake completion makes
    // the socket READY. A graceful close is already legal here.
    EXPECT_TRUE(client->qpSendReady());
    EXPECT_EQ(qpState(*client), IBV_QPS_RTS);

    // The accepted QP stays in RTR until the handshake message has been polled.
    ASSERT_EQ(server->state_.load(), IBSocket::State::ACCEPTED);
    EXPECT_FALSE(server->qpSendReady());
    EXPECT_EQ(qpState(*server), IBV_QPS_RTR);

    ASSERT_OK(TestUtils::wait(*server, Socket::kEventWritableFlag, 2000ms));
    ASSERT_OK(TestUtils::wait(*client, Socket::kEventWritableFlag, 2000ms));
    EXPECT_EQ(server->state_.load(), IBSocket::State::READY);
    EXPECT_TRUE(server->qpSendReady());
    EXPECT_EQ(qpState(*server), IBV_QPS_RTS);

    posts_ = 0;
    EXPECT_TRUE(client->closeGracefully(countPost));
    EXPECT_EQ(posts_, 1);
    ASSERT_OK(TestUtils::wait(*server, Socket::kEventReadableFlag, 2000ms));
    EXPECT_EQ(server->state_.load(), IBSocket::State::CLOSE);
  }

 private:
  // Unlike connect(), neither socket is polled, so both keep their post-negotiation state.
  Result<Void> connectRaw(IBSocket &socket) {
    auto addr = serverAddr();
    auto ctx = client_.serdeCtx(Address(addr.ip, addr.port, Address::TCP));
    return folly::coro::blockingWait(socket.connect(ctx, Duration{kConnectTimeout}, ibRuntime_));
  }

  static ibv_qp_state qpState(IBSocket &socket) {
    ibv_qp_attr attr{};
    ibv_qp_init_attr initAttr{};
    EXPECT_EQ(ibv_query_qp(socket.qp_.get(), &attr, IBV_QP_STATE, &initAttr), 0);
    return attr.qp_state;
  }

  static int countPost(ibv_qp *qp, ibv_send_wr *wr, ibv_send_wr **bad) {
    ++posts_;
    return ibv_post_send(qp, wr, bad);
  }

  static inline thread_local size_t posts_ = 0;
};

TEST_F(TestIBSocketSendReady, FailedConnectDoesNotPostToUnreadyQP) { failedConnectDoesNotPost(); }

TEST_F(TestIBSocketSendReady, ReadinessFollowsQPState) { readinessFollowsQPState(); }

TEST_F(TestIBSocket, CloseBeforeConnect) {
  auto config = TestUtils::testCfg();
  auto addr = serverAddr();
  Address tcpAddr(addr.ip, addr.port, Address::TCP);
  auto ctx = client_.serdeCtx(tcpAddr);

  auto socket = std::make_unique<IBSocket>(config);
  folly::coro::blockingWait(socket->close());
  ASSERT_ERROR(folly::coro::blockingWait(socket->connect(ctx, 1_s, ibRuntime_)), RPCCode::kSocketClosed);
}

// Pure unit test of IBSocket::peerIPFromGID(), no real IB device needed.
TEST(TestIBSocketPeerIP, PeerIPFromGID) {
  auto config = TestUtils::testCfg();
  IBSocket socket(config);

  // RoCE GID encodes an IPv4 address as IPv4-mapped IPv6 (::ffff:a.b.c.d).
  {
    IBConnectInfo info;
    info.linklayer = IBConnectRoCEInfo{};
    auto &gid = std::get<IBConnectRoCEInfo>(info.linklayer).gid;
    memset(gid.raw, 0, sizeof(gid.raw));
    gid.raw[10] = 0xff;
    gid.raw[11] = 0xff;
    gid.raw[12] = 10;
    gid.raw[13] = 1;
    gid.raw[14] = 2;
    gid.raw[15] = 3;
    socket.peerInfo_ = info;
    auto peerIP = socket.peerIPFromGID();
    ASSERT_TRUE(peerIP.has_value());
    EXPECT_EQ(peerIP->str(), "10.1.2.3");
  }

  // RoCE GID that is not IPv4-mapped.
  {
    IBConnectInfo info;
    info.linklayer = IBConnectRoCEInfo{};
    auto &gid = std::get<IBConnectRoCEInfo>(info.linklayer).gid;
    memset(gid.raw, 0xff, sizeof(gid.raw));
    socket.peerInfo_ = info;
    EXPECT_FALSE(socket.peerIPFromGID().has_value());
  }

  // InfiniBand link layer has no GID.
  {
    IBConnectInfo info;
    info.linklayer = IBConnectIBInfo{};
    socket.peerInfo_ = info;
    EXPECT_FALSE(socket.peerIPFromGID().has_value());
  }
}

}  // namespace hf3fs::net::test
