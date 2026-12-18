#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <sys/socket.h>
#include <thread>
#include <vector>

#include "common/net/Client.h"
#include "common/net/Transport.h"
#include "common/utils/FdWrapper.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net {

// TCP does not prefill additional slots. Publish real connected TCP transports to
// verify that every same-address standby slot is excluded from RDMA probes.
class ConnectionProbeTestHelper {
 public:
  static Result<TransportPtr> connect(IOWorker &worker, Address addr, uint32_t slot) {
    return folly::coro::blockingWait(connectImpl(worker, addr, slot).scheduleOn(&worker.connExecutor_));
  }

 private:
  static CoTryTask<TransportPtr> connectImpl(IOWorker &worker, Address addr, uint32_t slot) {
    auto transport = Transport::create(addr, worker);
    CO_RETURN_ON_ERROR(co_await transport->connect(addr, 2_s, worker.ibsocketRuntime(), slot));
    CO_RETURN_ON_ERROR(worker.eventLoopPool_.add(transport, EPOLLIN | EPOLLOUT | EPOLLET));
    co_return worker.connMgr_.addOutcome(std::move(transport), slot);
  }
};

namespace test {
namespace {
using namespace std::chrono_literals;

// Keep real TCP connections open and count received bytes without responding.
// An accidental probe is observable both as traffic and, after its timeout, as
// an invalidated transport.
class ProbePeer {
 public:
  struct Connection {
    explicit Connection(int fd)
        : socket(fd) {}
    FdWrapper socket;
    std::atomic<size_t> receivedBytes{0};
    std::thread thread;
  };

  ~ProbePeer() {
    stopping_ = true;
    if (listener_.valid()) {
      ::shutdown(listener_, SHUT_RDWR);
    }
    if (acceptThread_.joinable()) {
      acceptThread_.join();
    }
    for (auto &connection : connections_) {
      ::shutdown(connection->socket, SHUT_RDWR);
    }
    for (auto &connection : connections_) {
      connection->thread.join();
    }
  }

  bool start() {
    listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (!listener_.valid()) {
      return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) || ::listen(listener_, 32)) {
      return false;
    }
    socklen_t length = sizeof(addr);
    if (::getsockname(listener_, reinterpret_cast<sockaddr *>(&addr), &length)) {
      return false;
    }
    address_ = Address{addr.sin_addr.s_addr, ntohs(addr.sin_port), Address::TCP};
    acceptThread_ = std::thread([this] {
      while (!stopping_) {
        auto fd = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
          break;
        }
        auto connection = std::make_shared<Connection>(fd);
        std::lock_guard lock(mutex_);
        connections_.push_back(connection);
        connection->thread = std::thread([this, connection] { serve(*connection); });
      }
    });
    return true;
  }

  Address address() const { return address_; }

  std::vector<std::shared_ptr<Connection>> connections() {
    std::lock_guard lock(mutex_);
    return connections_;
  }

  size_t receivedBytes() {
    size_t result = 0;
    for (auto &connection : connections()) {
      result += connection->receivedBytes.load();
    }
    return result;
  }

  Result<TransportPtr> addIncoming(IOWorker &worker) {
    FdWrapper socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = address_.ip;
    addr.sin_port = htons(address_.port);
    if (!socket.valid() || ::connect(socket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr))) {
      return makeError(RPCCode::kConnectFailed);
    }
    return worker.addTcpSocket(folly::NetworkSocket::fromFd(socket.release()));
  }

 private:
  void serve(Connection &connection) {
    std::array<char, 1024> buffer;
    while (!stopping_) {
      auto count = ::recv(connection.socket, buffer.data(), buffer.size(), 0);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return;
      }
      connection.receivedBytes += count;
    }
  }

  FdWrapper listener_;
  Address address_{};
  std::atomic<bool> stopping_{false};
  std::mutex mutex_;
  std::vector<std::shared_ptr<Connection>> connections_;
  std::thread acceptThread_;
};

class TestConnectionProbe : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(peer_.start());
    config_.connection_probe().set_interval(30_ms);
    config_.connection_probe().set_timeout(50_ms);
    config_.connection_probe().set_failure_threshold(1);
    config_.io_worker().transport_pool().set_max_connections(3);
  }

  void TearDown() override {
    if (client_) {
      client_->stopAndJoin();
    }
  }

  Result<Void> startClient(bool enabled) {
    config_.connection_probe().set_enabled(enabled);
    client_ = std::make_unique<Client>(config_);
    return client_->start();
  }

  template <class Predicate>
  static bool waitUntil(Predicate predicate, std::chrono::milliseconds timeout = 3s) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) {
        return true;
      }
      std::this_thread::sleep_for(2ms);
    }
    return predicate();
  }

  ProbePeer peer_;
  Client::Config config_;
  std::unique_ptr<Client> client_;
};

TEST_F(TestConnectionProbe, EnabledProbeSkipsSilentTcpConnections) {
  ASSERT_OK(startClient(true));
  auto transport = folly::coro::blockingWait(client_->ioWorker().acquireTransport(AddressList(peer_.address()), 2_s));
  ASSERT_OK(transport);
  ASSERT_TRUE(waitUntil([&] { return peer_.connections().size() == 1; }));

  // Wait across several probe intervals and timeout budgets. An unresponsive TCP
  // peer must receive no probe and must not be invalidated by the RDMA-only loop.
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(peer_.receivedBytes(), 0);
  EXPECT_FALSE((*transport)->hasSentMessage());
  EXPECT_FALSE((*transport)->invalidated());
  EXPECT_EQ(client_->ioWorker().snapshotOutcomeTransports().size(), 1);
}

TEST_F(TestConnectionProbe, HotEnableDisableSkipsAllTcpSlotsAndIncoming) {
  ASSERT_OK(startClient(false));
  std::vector<TransportPtr> transports;
  for (uint32_t slot = 0; slot < 3; ++slot) {
    auto transport = ConnectionProbeTestHelper::connect(client_->ioWorker(), peer_.address(), slot);
    ASSERT_OK(transport);
    transports.push_back(*transport);
  }
  auto incoming = peer_.addIncoming(client_->ioWorker());
  ASSERT_OK(incoming);
  ASSERT_TRUE(waitUntil([&] { return peer_.connections().size() == 4; }));
  ASSERT_EQ(client_->ioWorker().snapshotOutcomeTransports().size(), 3);
  config_.connection_probe().set_max_concurrency(1);

  for (bool enabled : {false, true, false, true}) {
    SCOPED_TRACE(enabled);
    config_.connection_probe().set_enabled(enabled);
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(peer_.receivedBytes(), 0);
    for (auto &transport : transports) {
      EXPECT_FALSE(transport->hasSentMessage());
      EXPECT_FALSE(transport->invalidated());
    }
    EXPECT_FALSE((*incoming)->hasSentMessage());
    EXPECT_FALSE((*incoming)->invalidated());
    EXPECT_EQ(client_->ioWorker().snapshotOutcomeTransports().size(), 3);
  }
}

TEST(TestConnectionProbeLifecycle, StopBeforeStartIsIdempotent) {
  Client::Config config;
  config.connection_probe().set_enabled(true);
  {
    Client client(config);
    client.stopAndJoin();
    client.stopAndJoin();
  }
  // Destruction also covers the path with no explicit start or stop.
  { Client client(config); }
}

TEST(TestConnectionProbeLifecycle, StopInterruptsSleepingProbeWithoutConnections) {
  Client::Config config;
  config.connection_probe().set_enabled(true);
  config.connection_probe().set_interval(1_h);
  Client client(config);
  ASSERT_OK(client.start());
  std::this_thread::sleep_for(50ms);
  auto start = std::chrono::steady_clock::now();
  client.stopAndJoin();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  client.stopAndJoin();
}

}  // namespace
}  // namespace test
}  // namespace hf3fs::net
