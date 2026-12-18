#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <functional>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_set>

#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/net/Waiter.h"
#include "common/net/ib/IBConnectService.h"
#include "common/utils/Address.h"
#include "common/utils/FdWrapper.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

using namespace std::chrono_literals;

constexpr uint32_t kLoopbackIP = 0x0100007f;  // 127.0.0.1

// Keep a loopback port reserved without listening: connects reliably fail with
// ECONNREFUSED until the test calls listen(), without another test stealing it.
class BoundLoopbackSocket {
 public:
  explicit BoundLoopbackSocket(uint16_t beforePort = 0)
      : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
    EXPECT_GE(static_cast<int>(fd_), 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // A constrained port lets failover tests put a refused address before a live
    // listener in canonical order, while retaining its reservation throughout.
    uint16_t port = beforePort == 0 ? 0 : beforePort - 1;
    int bindResult;
    while (true) {
      addr.sin_port = htons(port);
      bindResult = ::bind(fd_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
      if (bindResult == 0 || errno != EADDRINUSE || port <= 1) {
        break;
      }
      --port;
    }
    EXPECT_EQ(bindResult, 0);
    socklen_t len = sizeof(addr);
    EXPECT_EQ(::getsockname(fd_, reinterpret_cast<struct sockaddr *>(&addr), &len), 0);
    address_ = Address{kLoopbackIP, ntohs(addr.sin_port), Address::TCP};
  }

  Address address() const { return address_; }
  int listen(int backlog = 16) { return ::listen(fd_, backlog); }
  int fd() const { return fd_; }

 private:
  FdWrapper fd_;
  Address address_;
};

// Fill a listen(0) queue so new TCP handshakes time out, without relying on an
// unreachable host or changing network settings. The reserved port sorts before
// the healthy negotiation listener used by the test.
class SaturatedLoopbackListener {
 public:
  explicit SaturatedLoopbackListener(uint16_t beforePort)
      : listener_(beforePort) {}

  void start() {
    ASSERT_EQ(listener_.listen(0), 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(listener_.address().port);
    filler_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    ASSERT_TRUE(filler_.valid());
    auto result = ::connect(filler_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
    ASSERT_TRUE(result == 0 || (result == -1 && errno == EINPROGRESS));
    struct pollfd writable {
      filler_, POLLOUT, 0
    };
    ASSERT_EQ(::poll(&writable, 1, 1000), 1);
    int error = 0;
    socklen_t len = sizeof(error);
    ASSERT_EQ(::getsockopt(filler_, SOL_SOCKET, SO_ERROR, &error, &len), 0);
    ASSERT_EQ(error, 0);
    struct pollfd readable {
      listener_.fd(), POLLIN, 0
    };
    ASSERT_EQ(::poll(&readable, 1, 1000), 1);
    ASSERT_NE(readable.revents & POLLIN, 0);
  }

  Address address() const { return listener_.address(); }
  FdWrapper releaseBacklog() { return FdWrapper(::accept4(listener_.fd(), nullptr, nullptr, SOCK_CLOEXEC)); }

 private:
  BoundLoopbackSocket listener_;
  FdWrapper filler_;
};

void expectConnectionRefused(const Status &error) {
  EXPECT_EQ(error.code(), RPCCode::kConnectFailed) << error.describe();
  EXPECT_NE(error.message().find("Socket not open"), std::string_view::npos) << error.describe();
  EXPECT_NE(error.message().find("Connection refused"), std::string_view::npos) << error.describe();
}

void assertMissingUnixSocket(Address addr) {
  auto path = addr.domainSocketPath();
  ASSERT_OK(path);
  ASSERT_EQ(::access(path->c_str(), F_OK), -1);
  ASSERT_EQ(errno, ENOENT);
}

void expectMissingUnixSocket(const Status &error) {
  EXPECT_EQ(error.code(), RPCCode::kConnectFailed) << error.describe();
  EXPECT_NE(error.message().find("No such file or directory"), std::string_view::npos) << error.describe();
}

class EchoServiceImpl : public serde::ServiceWrapper<EchoServiceImpl, Echo> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &, const EchoReq &req) {
    EchoRsp rsp;
    rsp.val = req.val;
    co_return rsp;
  }
  CoTryTask<HelloRsp> hello(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
  CoTryTask<HelloRsp> fail(serde::CallContext &, const HelloReq &) {
    co_return makeError(RPCCode::kInvalidMessageType, "failed");
  }
  CoTryTask<HelloRsp> adminOp(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
};

// ===== AddressList =====

TEST(TestAddressList, Basics) {
  Address a{kLoopbackIP, 8000, Address::TCP};
  Address b{kLoopbackIP, 8001, Address::TCP};
  Address aRDMA{kLoopbackIP, 8000, Address::RDMA};

  AddressList empty;
  ASSERT_TRUE(empty.empty());
  ASSERT_EQ(empty.front(), Address{});

  // Implicit conversion from a single address.
  AddressList single = a;
  ASSERT_EQ(single.size(), 1);
  ASSERT_EQ(single.front(), a);
  ASSERT_EQ(single.str(), a.str());

  // Canonical order and deduplication include the address type.
  AddressList list{aRDMA, b, a, aRDMA, a};
  ASSERT_EQ(list.size(), 3);
  ASSERT_EQ(list[0], a);
  ASSERT_EQ(list[1], b);
  ASSERT_EQ(list[2], aRDMA);
  ASSERT_TRUE(list.contains(b));
  ASSERT_FALSE(list.contains(Address{kLoopbackIP, 8002, Address::TCP}));

  // Invalid (0.0.0.0:0) addresses are dropped.
  AddressList zero{Address{}, Address{0, 0, Address::RDMA}};
  ASSERT_TRUE(zero.empty());

  // Construct from a span.
  std::vector<Address> vec{b, a, b};
  auto fromSpan = AddressList::from(vec);
  ASSERT_EQ(fromSpan.size(), 2);
  ASSERT_EQ(fromSpan, (AddressList{a, b}));
}

TEST(TestAddressList, CanonicalIdentityAcrossInsertionOrders) {
  Address first{kLoopbackIP, 8000, Address::RDMA};
  Address second{kLoopbackIP, 8001, Address::RDMA};
  Address third{kLoopbackIP, 8002, Address::RDMA};
  Address fourth{kLoopbackIP, 8003, Address::RDMA};
  Address fifth{kLoopbackIP, 8004, Address::RDMA};
  const AddressList expected{first, second, third, fourth, fifth};
  // Cover head, middle, and tail insertion, including growth past inline storage.
  std::array addresses{first, second, third, fourth, fifth};
  std::unordered_set<AddressList> endpoints;
  do {
    AddressList inserted;
    for (auto addr : addresses) {
      inserted.push(addr);
      inserted.push(addr);
      inserted.push(Address{});
    }
    auto fromSpan = AddressList::from(addresses);
    EXPECT_EQ(inserted, expected);
    EXPECT_EQ(fromSpan, expected);
    EXPECT_EQ(inserted.front(), first);
    EXPECT_EQ(inserted.str(), expected.str());
    EXPECT_EQ(std::hash<AddressList>{}(inserted), std::hash<AddressList>{}(expected));
    endpoints.insert(std::move(inserted));
    endpoints.insert(std::move(fromSpan));
  } while (std::next_permutation(addresses.begin(), addresses.end(), [](Address lhs, Address rhs) {
    return uint64_t(lhs) < uint64_t(rhs);
  }));
  EXPECT_EQ(endpoints.size(), 1);
  EXPECT_NE(expected, (AddressList{first, third}));
  EXPECT_NE(expected, AddressList(first));
  endpoints.insert(AddressList(first));
  endpoints.insert(AddressList{});
  EXPECT_EQ(endpoints.size(), 3);
}

TEST(TestAddressList, TCPNormalizationSortsAndDeduplicates) {
  Address first{kLoopbackIP, 8000, Address::RDMA};
  const Address second{kLoopbackIP, 8001, Address::TCP};
  const AddressList mixed{second, first, first.tcp(), Address{kLoopbackIP, 8001, Address::IPoIB}};
  const AddressList expected{first.tcp(), second};

  EXPECT_EQ(mixed.size(), 4);
  EXPECT_NE(mixed, expected);
  EXPECT_EQ(mixed.tcp(), expected);
  EXPECT_EQ(std::hash<AddressList>{}(mixed.tcp()), std::hash<AddressList>{}(expected));
  EXPECT_EQ(mixed.tcp().tcp(), expected);
  EXPECT_TRUE(AddressList{}.tcp().empty());
}

TEST(TestAddressList, RDMAPathStateFollowsGroupAcrossAddressOrderAndProtocol) {
  Address first{kLoopbackIP, 8000, Address::RDMA};
  Address second{kLoopbackIP, 8001, Address::RDMA};
  Address third{kLoopbackIP, 8002, Address::RDMA};
  const AddressList group{first, second};
  const AddressList reversedTCP{second.tcp(), first.tcp()};
  const AddressList other{first, third};
  IBSocketRuntime runtime;
  constexpr uint64_t nic = 123;

  runtime.setSlotNic(group, 1, nic);
  EXPECT_EQ(runtime.slotNic(reversedTCP, 1), nic);
  EXPECT_EQ(runtime.slotNic(other, 1), 0);
  EXPECT_EQ(runtime.slotNic(first, 1), 0);
  runtime.markPathFailure(group, nic);
  EXPECT_TRUE(runtime.isPathSuppressed(reversedTCP, nic, 5_s));
  EXPECT_FALSE(runtime.isPathSuppressed(other, nic, 5_s));
  EXPECT_FALSE(runtime.isPathSuppressed(first, nic, 5_s));
  runtime.markPathSuccess(reversedTCP, nic);
  EXPECT_FALSE(runtime.isPathSuppressed(group, nic, 5_s));
}

// ===== Address health tracking =====

TEST(TestAddressHealth, SuppressionAndCooldown) {
  ConnectionManager::Config config;
  config.set_failover_cooldown(200_ms);
  ConnectionManager manager(config);

  Address addr{kLoopbackIP, 9999, Address::TCP};
  ASSERT_FALSE(manager.addressSuppressed(addr));

  manager.markAddressFailure(addr);
  ASSERT_TRUE(manager.addressSuppressed(addr));

  // Success resets the failure state.
  manager.markAddressSuccess(addr);
  ASSERT_FALSE(manager.addressSuppressed(addr));

  // Suppression expires after the cooldown.
  manager.markAddressFailure(addr);
  ASSERT_TRUE(manager.addressSuppressed(addr));
  std::this_thread::sleep_for(300ms);
  ASSERT_FALSE(manager.addressSuppressed(addr));

  // Invalid address is a no-op.
  manager.markAddressFailure(Address{});
  ASSERT_FALSE(manager.addressSuppressed(Address{}));
}

// ===== Multi-address acquire =====

class TestMultiAddress : public ::testing::Test {
 protected:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::TCP);
    server_ = std::make_unique<Server>(serverConfig_);
    server_->addSerdeService(std::make_unique<EchoServiceImpl>());
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    clientConfig_.thread_pool().set_num_connect_threads(1);
    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
  }

  void TearDown() override {
    if (client_) {
      client_->stopAndJoin();
    }
    if (server_) {
      server_->stopAndJoin();
    }
  }

  Address serverAddr() const { return server_->groups().front()->addressList().front(); }

  void waitForFailure(Address addr) {
    auto deadline = RelativeTime::now() + 2_s;
    while (!client_->ioWorker().addressSuppressed(addr) && RelativeTime::now() < deadline) {
      std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(client_->ioWorker().addressSuppressed(addr));
  }

  Client::Config clientConfig_;
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::unique_ptr<Client> client_;
};

TEST_F(TestMultiAddress, AcquireRetriesRefusedConnectionUntilListening) {
  BoundLoopbackSocket socket;
  auto addr = socket.address();
  auto result = client_->ioWorker().acquireTransport(addr, 5_s).scheduleOn(&client_->tpg().connThreadPool()).start();

  ASSERT_NO_FATAL_FAILURE(waitForFailure(addr));
  ASSERT_FALSE(result.isReady());
  ASSERT_EQ(socket.listen(), 0);

  auto transport = folly::coro::blockingWait(std::move(result));
  ASSERT_OK(transport);
  ASSERT_EQ((*transport)->serverAddr(), addr);
  ASSERT_FALSE(client_->ioWorker().addressSuppressed(addr));
}

TEST_F(TestMultiAddress, AcquireMultipleAddressesRetryUntilListening) {
  BoundLoopbackSocket socket1;
  BoundLoopbackSocket socket2;
  const AddressList addrs{socket1.address(), socket2.address()};
  auto addr1 = addrs[0];
  auto addr2 = addrs[1];
  auto result = client_->ioWorker()
                    .acquireTransport(AddressList{addr1, addr2}, 5_s)
                    .scheduleOn(&client_->tpg().connThreadPool())
                    .start();

  // Both addresses must fail before either starts listening. A later round in
  // this same acquire must revisit the previously refused address to succeed.
  ASSERT_NO_FATAL_FAILURE(waitForFailure(addr1));
  ASSERT_NO_FATAL_FAILURE(waitForFailure(addr2));
  ASSERT_FALSE(result.isReady());
  ASSERT_EQ((socket1.address() == addr1 ? socket1 : socket2).listen(), 0);

  auto transport = folly::coro::blockingWait(std::move(result));
  ASSERT_OK(transport);
  ASSERT_EQ((*transport)->serverAddr(), addr1);
  ASSERT_FALSE(client_->ioWorker().addressSuppressed(addr1));
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addr2));
}

TEST_F(TestMultiAddress, RetryLimitPreservesErrorAndResetsForNextAcquire) {
  BoundLoopbackSocket socket;
  auto addr = socket.address();
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);

  for (size_t request = 0; request < 2; ++request) {
    auto begin = RelativeTime::now();
    auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addr, 5_s));
    ASSERT_ERROR(result, RPCCode::kConnectFailed);
    expectConnectionRefused(result.error());
    // Each new acquire gets its own three attempts, including two retry delays,
    // and returns before either the retry time budget or request deadline.
    ASSERT_GE(RelativeTime::now() - begin, 200_ms);
    ASSERT_LT(RelativeTime::now() - begin, 2_s);
    ASSERT_TRUE(client_->ioWorker().addressSuppressed(addr));
  }

  // Exhausting this batch's attempt limit must still allow a later acquire to
  // start a new connection attempt while the address remains suppressed.
  ASSERT_EQ(socket.listen(), 0);
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addr, 2_s));
  ASSERT_OK(result);
  ASSERT_EQ((*result)->serverAddr(), addr);
  ASSERT_FALSE(client_->ioWorker().addressSuppressed(addr));
}

TEST_F(TestMultiAddress, RetryLimitWakesAllWaiters) {
  BoundLoopbackSocket socket;
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);
  std::vector<CoTryTask<TransportPtr>> tasks;
  for (size_t i = 0; i < 16; ++i) {
    tasks.push_back(client_->ioWorker().acquireTransport(socket.address(), 5_s));
  }

  auto begin = RelativeTime::now();
  // Start every waiter on the sole connection executor before its queued
  // connectLoop runs, so they all share the same three connection attempts.
  auto results = folly::coro::blockingWait(
      folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&client_->tpg().connThreadPool()).start());
  ASSERT_GE(RelativeTime::now() - begin, 200_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_EQ(results.size(), 16);
  for (const auto &result : results) {
    ASSERT_ERROR(result, RPCCode::kConnectFailed);
    expectConnectionRefused(result.error());
    EXPECT_EQ(result.error().message(), results.front().error().message());
  }
}

TEST_F(TestMultiAddress, AcquireDeadlinePreemptsRetryLimit) {
  BoundLoopbackSocket socket;
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(socket.address(), 50_ms));
  ASSERT_ERROR(result, RPCCode::kConnectTimeout);
  ASSERT_EQ(result.error().message(), "acquire connection timed out");
  ASSERT_GE(RelativeTime::now() - begin, 50_ms);
  ASSERT_LT(RelativeTime::now() - begin, 1_s);
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(socket.address()));
}

TEST_F(TestMultiAddress, AcquireStartsWithCanonicalFirstAddress) {
  BoundLoopbackSocket socket1;
  BoundLoopbackSocket socket2;
  const AddressList addrs{socket1.address(), socket2.address()};
  auto good = addrs[0];
  ASSERT_EQ((socket1.address() == good ? socket1 : socket2).listen(), 0);

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    // Reverse construction order must not change the first connection attempt.
    auto result = co_await client_->ioWorker().acquireTransport(AddressList{addrs[1], addrs[0]}, 2_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ((*result)->serverAddr(), good);
  }));

  // The dead address was never tried.
  ASSERT_FALSE(client_->ioWorker().addressSuppressed(addrs[1]));
}

TEST_F(TestMultiAddress, AcquireFailsOverToSecondAddress) {
  BoundLoopbackSocket socket1;
  BoundLoopbackSocket socket2;
  const AddressList addrs{socket1.address(), socket2.address()};
  auto bad = addrs[0];
  auto good = addrs[1];
  ASSERT_EQ((socket1.address() == good ? socket1 : socket2).listen(), 0);
  clientConfig_.io_worker().transport_pool().set_failover_slice(4_s);

  auto begin = RelativeTime::now();
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await client_->ioWorker().acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ((*result)->serverAddr(), good);
  }));
  // A retryable failure still wakes a multi-address waiter immediately, without
  // consuming its 2.5-second slice before trying the healthy sibling.
  ASSERT_LT(RelativeTime::now() - begin, 2_s);

  // The dead address is now suppressed; subsequent acquires reuse the good connection.
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(bad));
  ASSERT_FALSE(client_->ioWorker().addressSuppressed(good));

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await client_->ioWorker().acquireTransport(addrs, 1_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ((*result)->serverAddr(), good);
  }));
}

TEST_F(TestMultiAddress, AcquireAllAddressesRefusedUntilRetryLimit) {
  BoundLoopbackSocket socket1;
  BoundLoopbackSocket socket2;
  auto bad1 = socket1.address();
  auto bad2 = socket2.address();
  AddressList addrs{bad1, bad2};

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addrs, 5_s));
  ASSERT_ERROR(result, RPCCode::kConnectFailed);
  expectConnectionRefused(result.error());
  // The third failure occurs in the next round. Its original message is returned
  // as kConnectFailed before the endpoint's total acquire timeout expires.
  ASSERT_GE(RelativeTime::now() - begin, 100_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);

  ASSERT_TRUE(client_->ioWorker().addressSuppressed(bad1));
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(bad2));
}

TEST_F(TestMultiAddress, AcquireCountsTCPFailuresAcrossAddresses) {
  BoundLoopbackSocket socket1;
  BoundLoopbackSocket socket2;
  BoundLoopbackSocket socket3;
  BoundLoopbackSocket socket4;
  AddressList addrs{socket1.address(), socket2.address(), socket3.address(), socket4.address()};

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addrs, 5_s));
  ASSERT_ERROR(result, RPCCode::kConnectFailed);
  expectConnectionRefused(result.error());
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  // The limit belongs to the whole acquire: three different addresses exhaust
  // it, so the fourth address never starts a connection attempt.
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addrs[0]));
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addrs[1]));
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addrs[2]));
  ASSERT_FALSE(client_->ioWorker().addressSuppressed(addrs[3]));
}

TEST_F(TestMultiAddress, RPCReturnsOriginalConnectError) {
  BoundLoopbackSocket socket;
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);
  auto ctx = client_->serdeCtx(socket.address());
  Echo<> echo;
  EchoReq req;
  req.val = "foo";
  net::UserRequestOptions options;
  options.timeout = 5_s;

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(echo.echo(ctx, req, &options));
  ASSERT_ERROR(result, RPCCode::kConnectFailed);
  expectConnectionRefused(result.error());
  ASSERT_GE(RelativeTime::now() - begin, 200_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
}

TEST_F(TestMultiAddress, PermanentConnectErrorWakesAllWaiters) {
  // UNIX connections use the same TcpSocket connect path. ENOENT is not retried,
  // unlike the transient ECONNREFUSED errors exercised by the TCP tests above.
  BoundLoopbackSocket socket;
  Address addr{1, socket.address().port, Address::UNIX};
  ASSERT_NO_FATAL_FAILURE(assertMissingUnixSocket(addr));
  std::vector<CoTryTask<TransportPtr>> tasks;
  for (size_t i = 0; i < 16; ++i) {
    tasks.push_back(client_->ioWorker().acquireTransport(addr, 5_s));
  }

  auto begin = RelativeTime::now();
  auto results = folly::coro::blockingWait(
      folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&client_->tpg().connThreadPool()).start());
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_EQ(results.size(), 16);
  for (const auto &result : results) {
    ASSERT_ERROR(result, RPCCode::kConnectFailed);
    expectMissingUnixSocket(result.error());
    EXPECT_EQ(result.error().message(), results.front().error().message());
  }
}

TEST_F(TestMultiAddress, AcquireAllAddressesPermanentlyFailed) {
  BoundLoopbackSocket socket1;
  BoundLoopbackSocket socket2;
  Address addr1{1, socket1.address().port, Address::UNIX};
  Address addr2{1, socket2.address().port, Address::UNIX};
  ASSERT_NO_FATAL_FAILURE(assertMissingUnixSocket(addr1));
  ASSERT_NO_FATAL_FAILURE(assertMissingUnixSocket(addr2));

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(AddressList{addr1, addr2}, 5_s));
  ASSERT_ERROR(result, RPCCode::kConnectFailed);
  expectMissingUnixSocket(result.error());
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addr1));
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addr2));
}

TEST_F(TestMultiAddress, RPCReturnsPermanentConnectErrorImmediately) {
  BoundLoopbackSocket socket;
  Address addr{1, socket.address().port, Address::UNIX};
  ASSERT_NO_FATAL_FAILURE(assertMissingUnixSocket(addr));
  auto ctx = client_->serdeCtx(addr);
  Echo<> echo;
  EchoReq req;
  req.val = "foo";
  net::UserRequestOptions options;
  options.timeout = 5_s;

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(echo.echo(ctx, req, &options));
  ASSERT_ERROR(result, RPCCode::kConnectFailed);
  expectMissingUnixSocket(result.error());
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
}

TEST_F(TestMultiAddress, RPCWithFailover) {
  auto good = serverAddr();
  BoundLoopbackSocket unreachable(good.port);
  auto bad = unreachable.address();
  auto ctx = client_->serdeCtx(AddressList{bad, good});
  ASSERT_EQ(ctx.addrs().front(), bad);

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    Echo<> echo;
    net::UserRequestOptions options;
    options.timeout = 5_s;

    EchoReq req;
    req.val = "foo";
    auto result = co_await echo.echo(ctx, req, &options);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->val, "foo");
    CO_ASSERT_TRUE(client_->ioWorker().addressSuppressed(bad));

    // Subsequent requests reuse the established connection.
    req.val = "bar";
    result = co_await echo.echo(ctx, req, &options);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->val, "bar");
  }));
}

TEST_F(TestMultiAddress, RPCEmptyAddressList) {
  auto ctx = client_->serdeCtx(AddressList{Address{}});

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    Echo<> echo;
    EchoReq req;
    req.val = "foo";
    auto result = co_await echo.echo(ctx, req);
    CO_ASSERT_ERROR(result, RPCCode::kSendFailed);
  }));
}

TEST_F(TestMultiAddress, TimeoutMarksAddressFailure) {
  auto good = serverAddr();
  auto ctx = client_->serdeCtx(good);

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    Echo<> echo;
    net::UserRequestOptions options;
    options.timeout = 200_ms;

    // Warm up the connection.
    EchoReq req;
    req.val = "foo";
    auto result = co_await echo.echo(ctx, req, &options);
    CO_ASSERT_OK(result);
    CO_ASSERT_FALSE(client_->ioWorker().addressSuppressed(good));

    // A request timeout (with closeTransportOnTimeout) marks the address as failed.
    server_->setFrozen(true);
    result = co_await echo.echo(ctx, req, &options);
    CO_ASSERT_ERROR(result, RPCCode::kTimeout);
    CO_ASSERT_TRUE(client_->ioWorker().addressSuppressed(good));
    server_->setFrozen(false);
  }));
}

// Failover between two live servers: use the canonical first address; when it is
// suppressed, switch to the second; when it recovers, switch back.
TEST_F(TestMultiAddress, SwitchBetweenTwoServers) {
  Server::Config serverConfig2;
  serverConfig2.groups(0).set_network_type(Address::TCP);
  Server server2{serverConfig2};
  server2.addSerdeService(std::make_unique<EchoServiceImpl>());
  ASSERT_OK(server2.setup());
  ASSERT_OK(server2.start());
  SCOPE_EXIT { server2.stopAndJoin(); };

  const AddressList addrs{serverAddr(), server2.groups().front()->addressList().front()};
  auto addr1 = addrs[0];
  auto addr2 = addrs[1];
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    // Initially connect to the canonical first address.
    auto result = co_await ioWorker.acquireTransport(addrs, 2_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ((*result)->serverAddr(), addr1);

    // Suppress addr1: the fast path skips it and connects to addr2.
    ioWorker.markAddressFailure(addr1);
    result = co_await ioWorker.acquireTransport(addrs, 2_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ((*result)->serverAddr(), addr2);

    // addr1 recovers: the fast path prefers its pooled connection again.
    // NOTE: in production the reset happens automatically when a reconnect succeeds.
    ioWorker.markAddressSuccess(addr1);
    result = co_await ioWorker.acquireTransport(addrs, 2_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ((*result)->serverAddr(), addr1);
  }));
}

struct TimedOutNicState {
  std::array<uint64_t, 2> advertisedNics{};
  Duration healthyDelay{Duration::zero()};
  bool rejectFirstNic{false};
  std::atomic<uint64_t> nic{0};
  std::atomic<size_t> attempts{0};
  std::atomic<size_t> healthyAttempts{0};
};

class CountingIBConnectService : public serde::ServiceWrapper<CountingIBConnectService, IBConnect> {
 public:
  CountingIBConnectService(const IBSocket::Config &config, IOWorker &ioWorker)
      : service_(
            config,
            [&ioWorker](auto socket) { ASSERT_OK(ioWorker.addIBSocket(std::move(socket))); },
            [] { return 5_s; }) {}

  CoTryTask<IBQueryRsp> query(serde::CallContext &ctx, const IBQueryReq &req) {
    auto attempt = queries_.fetch_add(1);
    if (queryHook_) {
      queryHook_(ctx.packet().uuid);
    }
    if (attempt < queryFailures_) {
      co_return makeError(queryError_);
    }
    if (queryDelay_ > Duration::zero()) {
      co_await folly::coro::sleep(queryDelay_.asMs());
    }
    auto result = co_await service_.query(ctx, req);
    if (result && timedOutNic_) {
      // Exactly two compatible NICs make exhausting the temporary avoidance
      // list deterministic even on machines with more active devices.
      for (auto &device : result->devices) {
        std::erase_if(device.ports, [&](const auto &port) {
          auto nic = rdmaNicId(device.dev_name, port.port);
          return std::ranges::find(timedOutNic_->advertisedNics, nic) == timedOutNic_->advertisedNics.end();
        });
      }
      std::erase_if(result->devices, [](const auto &device) { return device.ports.empty(); });
    }
    co_return result;
  }

  CoTryTask<IBConnectRsp> connect(serde::CallContext &ctx, const IBConnectReq &req) {
    connects_.fetch_add(1);
    if (timedOutNic_) {
      auto nic = rdmaNicId(req.target_devname, req.target_port);
      uint64_t expected = 0;
      timedOutNic_->nic.compare_exchange_strong(expected, nic);
      if (timedOutNic_->nic.load() == nic) {
        ++timedOutNic_->attempts;
        if (timedOutNic_->rejectFirstNic) {
          co_return makeError(RPCCode::kRequestRefused, "selected NIC refused connection");
        }
        // Both TCP aliases stall the same NIC, so switching negotiation
        // addresses alone cannot recover the connection.
        co_await folly::coro::sleep(1500ms);
        co_return makeError(RPCCode::kTimeout, "selected NIC did not finish connecting");
      }
      ++timedOutNic_->healthyAttempts;
      if (timedOutNic_->healthyDelay > Duration::zero()) {
        co_await folly::coro::sleep(timedOutNic_->healthyDelay.asMs());
      }
    }
    if (connectDelay_ > Duration::zero()) {
      co_await folly::coro::sleep(connectDelay_.asMs());
    }
    co_return co_await service_.connect(ctx, req);
  }

  size_t connects() const { return connects_.load(); }
  size_t queries() const { return queries_.load(); }
  void delayQueries(Duration delay) { queryDelay_ = delay; }
  void delayConnects(Duration delay) { connectDelay_ = delay; }
  void onQuery(std::function<void(uint64_t)> hook) { queryHook_ = std::move(hook); }
  void timeOutFirstNic(std::shared_ptr<TimedOutNicState> state) { timedOutNic_ = std::move(state); }
  void failQueries(Status error, size_t count) {
    queryError_ = std::move(error);
    queryFailures_ = count;
  }

 private:
  std::atomic<size_t> connects_{0};
  std::atomic<size_t> queries_{0};
  Status queryError_{Status::OK};
  size_t queryFailures_{0};
  Duration queryDelay_{Duration::zero()};
  Duration connectDelay_{Duration::zero()};
  std::function<void(uint64_t)> queryHook_;
  std::shared_ptr<TimedOutNicState> timedOutNic_;
  IBConnectService service_;
};

class TestRDMAAddressList : public SetupIB {
 protected:
  void SetUp() override {
    // Two negotiation listeners for one server, each accepting RDMA connections.
    serverConfig_.set_groups_length(2);
    for (size_t i = 0; i < 2; ++i) {
      serverConfig_.groups(i).set_network_type(Address::TCP);
    }
    server_ = std::make_unique<Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    for (size_t i = 0; i < 2; ++i) {
      auto &group = *server_->groups()[i];
      services_[i] =
          std::make_shared<CountingIBConnectService>(serverConfig_.groups(i).io_worker().ibsocket(), group.ioWorker());
      ASSERT_OK(group.addSerdeService(std::shared_ptr(services_[i]), Address::TCP));
      ASSERT_OK(group.addSerdeService(std::make_shared<EchoServiceImpl>(), Address::RDMA));
    }
    ASSERT_OK(server_->start());

    // Match service indices to canonical address order so delay/failure tests
    // always exercise the intended first and second negotiation candidates.
    for (size_t i = 0; i < addresses_.size(); ++i) {
      addresses_[i] = server_->groups()[i]->addressList().front();
      addresses_[i].type = Address::RDMA;
    }
    if (uint64_t(addresses_[1]) < uint64_t(addresses_[0])) {
      std::swap(addresses_[0], addresses_[1]);
      std::swap(services_[0], services_[1]);
    }

    clientConfig_.connection_probe().set_enabled(false);
    clientConfig_.thread_pool().set_num_connect_threads(2);
    clientConfig_.io_worker().transport_pool().set_max_connections(1);
    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
  }

  void TearDown() override {
    if (client_) client_->stopAndJoin();
    if (server_) server_->stopAndJoin();
  }

  Address address(size_t index) const { return addresses_[index]; }

  size_t connects() const { return services_[0]->connects() + services_[1]->connects(); }

  // One negotiation round may start a connect RPC from each of two local ports.
  static bool isSingleConnectRound(size_t count) { return count >= 1 && count <= 2; }

  std::vector<ConnectionManager::OutcomeTransportRef> rdmaTransports() {
    auto transports = client_->ioWorker().snapshotOutcomeTransports();
    std::erase_if(transports, [](const auto &ref) { return !ref.addr.isRDMA(); });
    return transports;
  }

  void verifyBackgroundQueryTimeoutHealth(Duration retryBudget, bool secondSuppressed) {
    client_->stopAndJoin();
    clientConfig_.thread_pool().set_num_connect_threads(1);
    clientConfig_.io_worker().set_rdma_connect_timeout(1_s);
    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
    const AddressList addrs{address(0), address(1)};
    auto &worker = client_->ioWorker();
    for (size_t i = 0; i < addrs.size(); ++i) {
      services_[i]->delayQueries(2500_ms);
      auto tcp = folly::coro::blockingWait(worker.acquireTransport(addrs[i].tcp(), 2_s));
      ASSERT_OK(tcp);
    }
    struct TimeoutObservation {
      std::atomic<bool> timedOut{false};
      std::atomic<bool> completed{false};
    };
    auto observation = std::make_shared<TimeoutObservation>();
    services_[0]->onQuery([executor = &client_->tpg().connThreadPool(), observation](uint64_t uuid) {
      executor->add([uuid, observation] {
        // Waiter's independent timer removes the request before posting its
        // continuation. Hold that continuation briefly so millisecond rounding
        // cannot make the first attempt finish before its full allowance.
        auto deadline = RelativeTime::now() + 2_s;
        while (Waiter::instance().contains(uuid) && RelativeTime::now() < deadline) {
          std::this_thread::sleep_for(1ms);
        }
        auto timedOut = !Waiter::instance().contains(uuid);
        observation->timedOut.store(timedOut);
        if (timedOut) {
          std::this_thread::sleep_for(3ms);
        }
        observation->completed.store(true);
      });
    });
    ConnectionManager::Config config;
    config.set_connect_retry_max_time(retryBudget);
    config.set_failover_cooldown(30_s);
    ConnectionManager manager(config);
    auto stopManager = folly::makeGuard([&] { manager.stopAndJoin(); });

    // Run exactly one waiter-free round. No later acquire can retry a candidate
    // with a different budget and hide the first round's failure attribution.
    EXPECT_EQ(manager.getReady(addrs, worker), nullptr);
    auto deadline = RelativeTime::now() + 3_s;
    while (services_[1]->queries() == 0 && RelativeTime::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    ASSERT_EQ(services_[0]->queries(), 1);
    ASSERT_EQ(services_[1]->queries(), 1);
    // The second query is now in flight; joining waits for its result before
    // inspecting health, without introducing another foreground waiter.
    manager.stopAndJoin();
    EXPECT_TRUE(observation->timedOut.load());
    EXPECT_TRUE(observation->completed.load());
    EXPECT_EQ(connects(), 0);
    EXPECT_TRUE(manager.addressSuppressed(address(0)));
    EXPECT_EQ(manager.addressSuppressed(address(1)), secondSuppressed);
    for (auto addr : addrs) {
      EXPECT_FALSE(worker.addressSuppressed(addr.tcp()));
    }
  }

  void verifyNicTimeoutFailover(Duration healthyDelay, bool rejectFirstNic = false) {
    auto ctx = client_->serdeCtx(address(0).tcp());
    auto query = folly::coro::blockingWait(IBConnect<>::query(ctx, IBQueryReq{}));
    ASSERT_OK(query);
    auto first = query->selectDevice("timeout failover test", 0, 0);
    auto second = query->selectDevice("timeout failover test", 0, 1);
    ASSERT_OK(first);
    ASSERT_OK(second);
    auto faults = std::make_shared<TimedOutNicState>();
    faults->advertisedNics = {rdmaNicId(first->remoteDevName, first->remotePort),
                              rdmaNicId(second->remoteDevName, second->remotePort)};
    if (faults->advertisedNics[0] == faults->advertisedNics[1]) {
      GTEST_SKIP() << "requires two compatible RDMA NICs";
    }
    faults->healthyDelay = healthyDelay;
    faults->rejectFirstNic = rejectFirstNic;
    for (auto &service : services_) {
      service->timeOutFirstNic(faults);
    }
    clientConfig_.io_worker().set_rdma_connect_timeout(5_s);
    clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
    const AddressList addrs{address(0), address(1)};
    auto &worker = client_->ioWorker();
    auto &runtime = worker.ibsocketRuntime();
    const auto healthVersion = runtime.pathHealthVersion.load();

    // The sole connection slot must try another NIC. A short timeout alone
    // cannot blame a path, but an explicit refusal must remain suppressed.
    auto result = folly::coro::blockingWait(worker.acquireTransport(addrs, 3_s));
    ASSERT_OK(result);
    EXPECT_EQ((*result)->endpoint(), addrs);
    EXPECT_NE((*result)->ibSocket()->remoteNicId(), faults->nic.load());
    EXPECT_GE(faults->attempts.load(), 1);
    EXPECT_GE(faults->healthyAttempts.load(), 1);
    if (healthyDelay > 100_ms) {
      // The healthy NIC also exceeds the first round's slice. Revisit it with
      // a longer budget even when every NIC is suppressed or locally avoided.
      if (!rejectFirstNic) {
        EXPECT_GE(faults->attempts.load(), 2);
      }
      EXPECT_GE(faults->healthyAttempts.load(), 2);
    }
    EXPECT_EQ(rdmaTransports().size(), 1);
    EXPECT_FALSE(worker.transportPathSuspect(**result));
    if (rejectFirstNic) {
      auto cooldown = clientConfig_.io_worker().ibsocket().path_failover_cooldown();
      EXPECT_TRUE(runtime.isPathSuppressed(addrs.tcp(), faults->nic.load(), cooldown));
      EXPECT_FALSE(runtime.isPathSuppressed(addrs.tcp(), (*result)->ibSocket()->remoteNicId(), cooldown));
    } else {
      EXPECT_EQ(runtime.pathHealthVersion.load(), healthVersion);
      for (auto addr : addrs) {
        EXPECT_FALSE(worker.addressSuppressed(addr));
      }
    }
  }

  Client::Config clientConfig_;
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::unique_ptr<Client> client_;
  std::array<Address, 2> addresses_;
  std::array<std::shared_ptr<CountingIBConnectService>, 2> services_;
};

TEST_F(TestRDMAAddressList, OptionalAcquireUsesOneBackgroundConnectionAndRespectsCooldown) {
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  EXPECT_EQ(worker.tryAcquireTransport(AddressList{}), nullptr);
  for (auto addr : addrs) worker.markAddressFailure(addr);
  for (size_t i = 0; i < 16; ++i) EXPECT_EQ(worker.tryAcquireTransport(addrs), nullptr);
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(services_[0]->queries() + services_[1]->queries(), 0);

  // Expire the suppression and let repeated optional reads share one pool slot.
  clientConfig_.io_worker().transport_pool().set_failover_cooldown(1_ns);
  TransportPtr transport;
  const auto deadline = RelativeTime::now() + 5_s;
  while (!transport && RelativeTime::now() < deadline) {
    transport = worker.tryAcquireTransport(addrs);
    if (!transport) std::this_thread::sleep_for(1ms);
  }
  ASSERT_NE(transport, nullptr);
  ASSERT_TRUE(transport->isRDMA());
  EXPECT_TRUE(transport->ibSocket()->ready());
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(services_[0]->queries() + services_[1]->queries(), 1);
  EXPECT_EQ(rdmaTransports().size(), 1);
  EXPECT_EQ(worker.tryAcquireTransport(addrs), transport);
}

TEST_F(TestRDMAAddressList, FailedBackgroundHandshakeCoolsDownEndpoint) {
  clientConfig_.io_worker().set_rdma_connect_timeout(120_ms);
  clientConfig_.io_worker().transport_pool().set_failover_cooldown(30_s);
  for (auto &service : services_) {
    service->delayConnects(400_ms);
  }
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  EXPECT_EQ(worker.tryAcquireTransport(addrs), nullptr);

  auto deadline = RelativeTime::now() + 3_s;
  while (services_[1]->connects() == 0 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_GT(services_[0]->connects(), 0);
  ASSERT_GT(services_[1]->connects(), 0);

  // Give the original waiter-free round time to finish, then exercise repeated
  // non-blocking acquires while it is in cooldown.
  std::this_thread::sleep_for(300ms);
  auto before = connects();
  deadline = RelativeTime::now() + 250_ms;
  while (RelativeTime::now() < deadline) {
    EXPECT_EQ(worker.tryAcquireTransport(addrs), nullptr);
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_EQ(connects(), before);
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
    EXPECT_FALSE(worker.addressSuppressed(addr.tcp()));
  }

  // A blocking acquire may start immediately with a longer negotiation budget.
  clientConfig_.io_worker().set_rdma_connect_timeout(2_s);
  auto transport = folly::coro::blockingWait(worker.acquireTransport(addrs, 3_s));
  ASSERT_OK(transport);
  EXPECT_TRUE((*transport)->ibSocket()->ready());
}

TEST_F(TestRDMAAddressList, ConcurrentPermutationsEstablishOneConnection) {
  const AddressList forward{address(0), address(1)};
  const AddressList reverse{address(1), address(0)};
  std::vector<CoTryTask<TransportPtr>> tasks;
  for (size_t i = 0; i < 32; ++i) {
    tasks.push_back(client_->ioWorker().acquireTransport(i % 2 == 0 ? forward : reverse, 5_s));
  }
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  ASSERT_EQ(results.size(), 32);
  for (const auto &result : results) {
    ASSERT_OK(result);
    EXPECT_EQ(*result, *results.front());
    EXPECT_EQ((*result)->endpoint(), forward);
  }
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(services_[0]->queries() + services_[1]->queries(), 1);
  EXPECT_EQ(rdmaTransports().size(), 1);

  auto ctx = client_->serdeCtx(reverse);
  EchoReq request;
  request.val = "one connection for both address orders";
  auto reply = folly::coro::blockingWait(Echo<>::echo(ctx, request));
  ASSERT_OK(reply);
  EXPECT_EQ(reply->val, request.val);
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(services_[0]->queries() + services_[1]->queries(), 1);
}

TEST_F(TestRDMAAddressList, NegotiationFailoverReusesGroupConnection) {
  BoundLoopbackSocket unreachable(address(1).port);
  auto bad = unreachable.address();
  bad.type = Address::RDMA;
  const AddressList addrs{bad, address(1)};
  ASSERT_EQ(addrs.front(), bad);
  auto &worker = client_->ioWorker();
  auto first = folly::coro::blockingWait(worker.acquireTransport(addrs, 5_s));
  ASSERT_OK(first);
  EXPECT_EQ((*first)->serverAddr(), address(1));
  EXPECT_EQ((*first)->endpoint(), addrs);
  EXPECT_TRUE(worker.addressSuppressed(bad));

  auto reversed = folly::coro::blockingWait(worker.acquireTransport(AddressList{address(1), bad}, 5_s));
  ASSERT_OK(reversed);
  EXPECT_EQ(*first, *reversed);
  EXPECT_EQ(services_[0]->connects(), 0);
  EXPECT_PRED1(isSingleConnectRound, services_[1]->connects());
  EXPECT_EQ(services_[0]->queries(), 0);
  EXPECT_EQ(services_[1]->queries(), 1);
  EXPECT_EQ(rdmaTransports().size(), 1);
}

TEST_F(TestRDMAAddressList, TCPConnectTimeoutDeprioritizesRDMANegotiationAddress) {
  SaturatedLoopbackListener blackhole(address(1).port);
  ASSERT_NO_FATAL_FAILURE(blackhole.start());
  auto bad = blackhole.address();
  bad.type = Address::RDMA;
  const AddressList addrs{bad, address(1)};
  ASSERT_EQ(addrs.front(), bad);
  clientConfig_.io_worker().set_tcp_connect_timeout(200_ms);
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  auto &worker = client_->ioWorker();

  auto first = folly::coro::blockingWait(worker.acquireTransport(addrs, 2_s));
  ASSERT_OK(first);
  EXPECT_EQ((*first)->serverAddr(), address(1));
  // The RDMA slice expires before the TCP socket's real timeout. Wait for that
  // underlying attempt to finish and publish its own address failure.
  auto deadline = RelativeTime::now() + 2_s;
  while (!worker.addressSuppressed(bad.tcp()) && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_TRUE(worker.addressSuppressed(bad.tcp()));
  EXPECT_TRUE(worker.addressSuppressed(bad));

  // Let any incorrectly retried TCP connection complete so it is visible in
  // the pool, rather than relying on elapsed-time assertions to detect it.
  auto accepted = blackhole.releaseBacklog();
  ASSERT_TRUE(accepted.valid());
  worker.dropConnections(addrs);
  auto replacement = folly::coro::blockingWait(worker.acquireTransport(addrs, 2_s));
  ASSERT_OK(replacement);
  EXPECT_NE(*first, *replacement);
  EXPECT_EQ((*replacement)->serverAddr(), address(1));
  EXPECT_EQ((*replacement)->endpoint(), addrs);
  EXPECT_EQ(rdmaTransports().size(), 1);
  for (const auto &ref : worker.snapshotOutcomeTransports()) {
    EXPECT_NE(ref.addr, blackhole.address());
  }
}

TEST_F(TestRDMAAddressList, SuccessfulNegotiationClearsOnlyUsedTCPAddressFailure) {
  clientConfig_.io_worker().transport_pool().set_failover_cooldown(30_s);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  std::vector<TransportPtr> tcpTransports;
  for (auto addr : addrs) {
    auto transport = folly::coro::blockingWait(worker.acquireTransport(addr.tcp(), 2_s));
    ASSERT_OK(transport);
    tcpTransports.push_back(*transport);
    // A TCP RPC timeout can record a failure while its transport remains pooled.
    // A later RDMA handshake must restore this address without a TCP reconnect.
    worker.markAddressFailure(addr.tcp());
    worker.markAddressFailure(addr);
    ASSERT_TRUE(worker.addressSuppressed(addr.tcp()));
    ASSERT_TRUE(worker.addressSuppressed(addr));
  }

  auto result = folly::coro::blockingWait(worker.acquireTransport(addrs, 5_s));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->serverAddr(), address(0));
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_FALSE(worker.addressSuppressed(address(0).tcp()));
  EXPECT_FALSE(worker.addressSuppressed(address(0)));
  // A successful handshake proves nothing about the unused alias.
  EXPECT_TRUE(worker.addressSuppressed(address(1).tcp()));
  EXPECT_TRUE(worker.addressSuppressed(address(1)));
  EXPECT_EQ(services_[0]->queries(), 1);
  EXPECT_PRED1(isSingleConnectRound, services_[0]->connects());
  EXPECT_EQ(services_[1]->queries(), 0);
  EXPECT_EQ(services_[1]->connects(), 0);
  EXPECT_EQ(rdmaTransports().size(), 1);
  for (size_t i = 0; i < addrs.size(); ++i) {
    auto reused = folly::coro::blockingWait(worker.acquireTransport(addrs[i].tcp(), 2_s));
    ASSERT_OK(reused);
    EXPECT_EQ(*reused, tcpTransports[i]);
  }
}

TEST_F(TestRDMAAddressList, FullBackgroundQueryBudgetsMarkBothAddresses) {
  // Both candidates receive a planned one-second allowance. The first timeout's
  // scheduling and cleanup overhead must not hide the second address's failure.
  verifyBackgroundQueryTimeoutHealth(5_s, true);
}

TEST_F(TestRDMAAddressList, ShortBackgroundRoundDoesNotBlameClippedQuery) {
  // The shared retry budget leaves only half a second for the second query.
  // This is a real budget reduction, not ordinary first-attempt overhead.
  verifyBackgroundQueryTimeoutHealth(1500_ms, false);
}

TEST_F(TestRDMAAddressList, SlowNegotiationLeavesTimeForHealthySibling) {
  services_[0]->delayQueries(700_ms);
  clientConfig_.io_worker().transport_pool().set_failover_slice(2_s);
  const AddressList addrs{address(0), address(1)};

  // The request budget is shorter than both the first listener's response
  // delay and the configured slice. Its first attempt must reserve time for the
  // second listener instead of consuming the entire acquire timeout.
  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addrs, 600_ms));
  ASSERT_OK(result);
  EXPECT_LT(RelativeTime::now() - begin, 600_ms);
  EXPECT_EQ((*result)->serverAddr(), address(1));
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_EQ(services_[0]->queries(), 1);
  EXPECT_EQ(services_[0]->connects(), 0);
  EXPECT_EQ(services_[1]->queries(), 1);
  EXPECT_PRED1(isSingleConnectRound, services_[1]->connects());
  EXPECT_EQ(rdmaTransports().size(), 1);
}

TEST_F(TestRDMAAddressList, SlowQueriesSucceedAfterFirstFailoverRound) {
  for (auto &service : services_) {
    service->delayQueries(350_ms);
  }
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  // Neither healthy listener can answer within the first round's fast slice.
  // Subsequent rounds must allow a longer negotiation instead of timing out
  // every query at the same 100ms limit until the acquire budget expires.
  auto pending = worker.acquireTransport(addrs, 5_s).scheduleOn(&client_->tpg().connThreadPool()).start();
  auto deadline = RelativeTime::now() + 2_s;
  while (services_[0]->queries() + services_[1]->queries() < 3 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_GE(services_[0]->queries() + services_[1]->queries(), 3);
  // Observe health before a later success can clear a wrong failure mark.
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
  }
  auto result = folly::coro::blockingWait(std::move(pending));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_GE(services_[0]->queries(), 2);
  EXPECT_GE(services_[1]->queries(), 1);
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(rdmaTransports().size(), 1);
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
  }
}

TEST_F(TestRDMAAddressList, SlowConnectsDoNotSuppressHealthyAddressesOrPaths) {
  for (auto &service : services_) {
    service->delayConnects(350_ms);
  }
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  auto &runtime = worker.ibsocketRuntime();
  const auto healthVersion = runtime.pathHealthVersion.load();

  // The first round reaches connect RPCs but its local slices expire before
  // either listener responds. Those timeouts must not blame a healthy NIC;
  // a later round with enough time must establish the group's connection.
  auto pending = worker.acquireTransport(addrs, 5_s).scheduleOn(&client_->tpg().connThreadPool()).start();
  auto deadline = RelativeTime::now() + 2_s;
  while (connects() < 3 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_GE(connects(), 3);
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
  }
  EXPECT_EQ(runtime.pathHealthVersion.load(), healthVersion);
  auto result = folly::coro::blockingWait(std::move(pending));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_GE(services_[0]->connects(), 2);
  EXPECT_GE(services_[1]->connects(), 1);
  EXPECT_EQ(rdmaTransports().size(), 1);
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
  }
  EXPECT_FALSE(worker.transportPathSuspect(**result));
  // Checking the version also detects a wrong failure mark on a different NIC
  // or one later cleared by a successful connect.
  EXPECT_EQ(runtime.pathHealthVersion.load(), healthVersion);
}

TEST_F(TestRDMAAddressList, ShortConnectSliceTriesAnotherNicWithoutSuppressingPath) {
  verifyNicTimeoutFailover(Duration::zero());
}

TEST_F(TestRDMAAddressList, ExhaustedNicAvoidanceRetriesWithLongerConnectBudget) { verifyNicTimeoutFailover(350_ms); }

TEST_F(TestRDMAAddressList, ExhaustedNicAvoidancePreservesGlobalPathSuppression) {
  verifyNicTimeoutFailover(350_ms, true);
}

TEST_F(TestRDMAAddressList, LaterRoundQueryConsumptionDoesNotBlameHealthyNIC) {
  for (auto &service : services_) {
    service->delayQueries(350_ms);
    service->delayConnects(100_ms);
  }
  clientConfig_.io_worker().set_rdma_connect_timeout(200_ms);
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  auto &runtime = worker.ibsocketRuntime();
  const auto healthVersion = runtime.pathHealthVersion.load();

  // Initial rounds cannot finish the query. A later address budget grows above
  // the original 200ms timeout, but its 350ms query still leaves too little time
  // for the 100ms connect RPC. That clipped attempt must not blame the NIC; the
  // sibling can reuse the query result and complete the same group's handshake.
  auto result = folly::coro::blockingWait(worker.acquireTransport(addrs, 3_s));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_GE(connects(), 2);
  EXPECT_EQ(rdmaTransports().size(), 1);
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
  }
  EXPECT_FALSE(worker.transportPathSuspect(**result));
  // A later success might clear an erroneous failure entry; the version also
  // catches that transient failure, including one attributed to another NIC.
  EXPECT_EQ(runtime.pathHealthVersion.load(), healthVersion);
}

TEST_F(TestRDMAAddressList, QueryBudgetDoesNotMisattributeConnectTimeoutToNic) {
  services_[0]->failQueries(Status(RPCCode::kInvalidAddr, "permanent first-address error"), 1);
  services_[1]->delayQueries(300_ms);
  services_[1]->delayConnects(150_ms);
  clientConfig_.io_worker().set_rdma_connect_timeout(200_ms);
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  auto &runtime = worker.ibsocketRuntime();
  const auto healthVersion = runtime.pathHealthVersion.load();

  // The first listener is removed from retries. The second listener's query
  // times out in the fast round; its next attempt has 400ms total, but query
  // consumes 300ms and leaves less than the normal 200ms for the connect RPC.
  // That residual timeout must not mark the NIC, even though the whole attempt
  // had a larger budget. A later round can reuse the query and finish connecting.
  auto result = folly::coro::blockingWait(worker.acquireTransport(addrs, 5_s));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->serverAddr(), address(1));
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_EQ(services_[0]->queries(), 1);
  EXPECT_EQ(services_[0]->connects(), 0);
  EXPECT_GE(services_[1]->connects(), 2);
  EXPECT_EQ(rdmaTransports().size(), 1);
  EXPECT_FALSE(worker.transportPathSuspect(**result));
  // A success may clear a wrong failure mark, so also check the monotonic version.
  EXPECT_EQ(runtime.pathHealthVersion.load(), healthVersion);
}

TEST_F(TestRDMAAddressList, SharedLongWaiterPreservesShortWaitersFailoverBudget) {
  services_[0]->delayQueries(700_ms);
  clientConfig_.io_worker().transport_pool().set_failover_slice(2_s);
  // Run both acquire coroutines on the only connection executor so both waiters
  // are registered before their queued shared connect loop starts.
  client_->stopAndJoin();
  clientConfig_.thread_pool().set_num_connect_threads(1);
  client_ = std::make_unique<Client>(clientConfig_);
  ASSERT_OK(client_->start());
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  auto begin = RelativeTime::now();
  auto [shortWaiter, longWaiter] = folly::coro::blockingWait(
      folly::coro::collectAll(worker.acquireTransport(addrs, 600_ms), worker.acquireTransport(addrs, 5_s))
          .scheduleOn(&client_->tpg().connThreadPool())
          .start());
  ASSERT_OK(shortWaiter);
  ASSERT_OK(longWaiter);
  EXPECT_LT(RelativeTime::now() - begin, 600_ms);
  EXPECT_EQ(*shortWaiter, *longWaiter);
  EXPECT_EQ((*shortWaiter)->serverAddr(), address(1));
  EXPECT_EQ((*shortWaiter)->endpoint(), addrs);
  EXPECT_EQ(services_[0]->queries(), 1);
  EXPECT_EQ(services_[0]->connects(), 0);
  EXPECT_EQ(services_[1]->queries(), 1);
  EXPECT_PRED1(isSingleConnectRound, services_[1]->connects());
  EXPECT_EQ(rdmaTransports().size(), 1);
  EXPECT_FALSE(worker.addressSuppressed(address(0)));
}

TEST_F(TestRDMAAddressList, ExpiredWaiterDoesNotExhaustLaterAcquire) {
  for (auto &service : services_) {
    service->delayQueries(350_ms);
  }
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  auto expired = folly::coro::blockingWait(worker.acquireTransport(addrs, 100_ms));
  ASSERT_ERROR(expired, RPCCode::kConnectTimeout);
  EXPECT_EQ(connects(), 0);

  // Immediately attach a caller with enough time for a healthy negotiation.
  // The previous caller's expired budget must not end this acquire, whether
  // the old loop is still retiring or the new caller starts a fresh loop.
  auto result = folly::coro::blockingWait(worker.acquireTransport(addrs, 5_s));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(rdmaTransports().size(), 1);
}

TEST_F(TestRDMAAddressList, ExpiredShortWaiterDoesNotCancelSharedLongWaiter) {
  for (auto &service : services_) {
    service->delayQueries(350_ms);
  }
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  client_->stopAndJoin();
  clientConfig_.thread_pool().set_num_connect_threads(1);
  client_ = std::make_unique<Client>(clientConfig_);
  ASSERT_OK(client_->start());
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  // Both waiters join the same loop before it starts. Neither listener can
  // answer within the short waiter's lifetime, but that deadline must not
  // terminate the loop or fail the long waiter that is still attached.
  auto [shortWaiter, longWaiter] = folly::coro::blockingWait(
      folly::coro::collectAll(worker.acquireTransport(addrs, 100_ms), worker.acquireTransport(addrs, 5_s))
          .scheduleOn(&client_->tpg().connThreadPool())
          .start());
  ASSERT_ERROR(shortWaiter, RPCCode::kConnectTimeout);
  ASSERT_OK(longWaiter);
  EXPECT_EQ((*longWaiter)->endpoint(), addrs);
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(rdmaTransports().size(), 1);
  for (auto addr : addrs) {
    EXPECT_FALSE(worker.addressSuppressed(addr));
  }
}

TEST_F(TestRDMAAddressList, ContinuousShortWaitersDoNotStarveLongWaiter) {
  for (auto &service : services_) {
    service->delayQueries(500_ms);
  }
  clientConfig_.io_worker().transport_pool().set_failover_slice(100_ms);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  std::vector<CoTryTask<TransportPtr>> tasks;
  tasks.push_back(worker.acquireTransport(addrs, 3_s));
  for (size_t i = 0; i < 60; ++i) {
    tasks.push_back(folly::coro::co_invoke([&, delay = std::chrono::milliseconds(i * 50)]() -> CoTryTask<TransportPtr> {
      co_await folly::coro::sleep(delay);
      co_return co_await worker.acquireTransport(addrs, 200_ms);
    }));
  }
  // There is always a short deadline while the long caller waits. Later
  // rounds must still give a healthy query its full 500ms to make progress.
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  ASSERT_OK(results.front());
  EXPECT_EQ((*results.front())->endpoint(), addrs);
  size_t expired = 0;
  size_t succeeded = 0;
  for (size_t i = 1; i < results.size(); ++i) {
    if (!results[i]) {
      EXPECT_EQ(results[i].error().code(), RPCCode::kConnectTimeout) << results[i].error().describe();
      ++expired;
    } else {
      EXPECT_EQ(*results[i], *results.front());
      ++succeeded;
    }
  }
  EXPECT_GT(expired, 0);
  EXPECT_GT(succeeded, 0);
  EXPECT_PRED1(isSingleConnectRound, connects());
  EXPECT_EQ(rdmaTransports().size(), 1);
}

TEST_F(TestRDMAAddressList, RetryableNegotiationSurvivesTerminalSiblingError) {
  services_[0]->failQueries(Status(RPCCode::kRequestRefused, "temporary first-address refusal"), 1);
  services_[1]->failQueries(Status(RPCCode::kInvalidAddr, "permanent second-address error"), 10);
  const AddressList addrs{address(0), address(1)};

  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addrs, 5_s));
  ASSERT_OK(result);
  EXPECT_EQ((*result)->serverAddr(), address(0));
  EXPECT_EQ((*result)->endpoint(), addrs);
  EXPECT_EQ(services_[0]->queries(), 2);
  EXPECT_EQ(services_[1]->queries(), 1);
  EXPECT_PRED1(isSingleConnectRound, services_[0]->connects());
  EXPECT_EQ(services_[1]->connects(), 0);
  EXPECT_EQ(rdmaTransports().size(), 1);
}

TEST_F(TestRDMAAddressList, FailureRepairRetainsGroupIdentity) {
  const AddressList forward{address(0), address(1)};
  const AddressList reverse{address(1), address(0)};
  auto &worker = client_->ioWorker();
  auto first = folly::coro::blockingWait(worker.acquireTransport(forward, 5_s));
  ASSERT_OK(first);
  EXPECT_PRED1(isSingleConnectRound, connects());
  (*first)->invalidate();

  auto replacement = folly::coro::blockingWait(worker.acquireTransport(reverse, 5_s));
  ASSERT_OK(replacement);
  EXPECT_NE(*first, *replacement);
  EXPECT_EQ((*replacement)->endpoint(), forward);
  // The first round's alternate may still be in flight at invalidation. A
  // replacement can use that connection or come from a new two-port round.
  const auto attempts = connects();
  EXPECT_GE(attempts, 2);
  EXPECT_LE(attempts, 4);
  auto snapshot = rdmaTransports();
  ASSERT_EQ(snapshot.size(), 1);
  EXPECT_EQ(worker.acquireOutcomeTransport(snapshot.front()), *replacement);
}

}  // namespace
}  // namespace hf3fs::net::test
