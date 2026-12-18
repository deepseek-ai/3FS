#include <cerrno>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>

#include "common/net/IOWorker.h"
#include "common/net/Network.h"
#include "common/net/Processor.h"
#include "common/net/Transport.h"
#include "common/net/TransportPool.h"
#include "common/utils/FdWrapper.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net::test {
namespace {

// Linux allows one completed connection in a listen(0) accept queue. Keeping
// that connection queued makes subsequent loopback SYNs time out until accept(),
// without depending on an unreachable host or changing network configuration.
class SaturatedLoopbackListener {
 public:
  void start() {
    listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    ASSERT_TRUE(listener_.valid());
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(listener_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::listen(listener_, 0), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(::getsockname(listener_, reinterpret_cast<struct sockaddr *>(&addr), &len), 0);
    address_ = Address{addr.sin_addr.s_addr, ntohs(addr.sin_port), Address::TCP};

    filler_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    ASSERT_TRUE(filler_.valid());
    auto result = ::connect(filler_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
    ASSERT_TRUE(result == 0 || (result == -1 && errno == EINPROGRESS));
    struct pollfd writable {
      filler_, POLLOUT, 0
    };
    ASSERT_EQ(::poll(&writable, 1, 1000), 1);
    int error = 0;
    len = sizeof(error);
    ASSERT_EQ(::getsockopt(filler_, SOL_SOCKET, SO_ERROR, &error, &len), 0);
    ASSERT_EQ(error, 0);
    // Wait for the server to finish processing the handshake too.
    struct pollfd readable {
      listener_, POLLIN, 0
    };
    ASSERT_EQ(::poll(&readable, 1, 1000), 1);
    ASSERT_NE(readable.revents & POLLIN, 0);
  }

  Address address() const { return address_; }
  FdWrapper releaseBacklog() { return FdWrapper(::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC)); }

 private:
  FdWrapper listener_;
  FdWrapper filler_;
  Address address_;
};

class TestTransportSet : public ::testing::Test {
 protected:
  TransportPtr createTransport() { return Transport::create(Address{0x0100007f, 8000, Address::TCP}, ioWorker_); }

  CPUExecutorGroup procExecutor_{1, "proc"};
  CPUExecutorGroup ioExecutor_{1, "io"};
  folly::IOThreadPoolExecutor connExecutor_{1};
  serde::Services serdeServices_;
  Processor::Config processorConfig_{};
  Processor processor_{serdeServices_, procExecutor_, processorConfig_};
  IOWorker::Config ioWorkerConfig_{};
  IOWorker ioWorker_{processor_, ioExecutor_, connExecutor_, ioWorkerConfig_};

  TransportSet set_;
};

TEST_F(TestTransportSet, AddAcquireRemove) {
  ASSERT_EQ(set_.acquire(0), nullptr);

  auto a = createTransport();
  ASSERT_EQ(set_.add(a, 0), nullptr);
  ASSERT_EQ(set_.acquire(0), a);
  ASSERT_EQ(set_.transports().size(), 1);

  ASSERT_TRUE(set_.remove(a));
  ASSERT_EQ(set_.acquire(0), nullptr);
  ASSERT_TRUE(set_.transports().empty());
  ASSERT_FALSE(set_.remove(a));
}

TEST_F(TestTransportSet, AddDisplacesOldTransportInSameSlot) {
  auto a = createTransport();
  auto b = createTransport();

  ASSERT_EQ(set_.add(a, 0), nullptr);
  // Adding another transport to the same slot displaces (and returns) the old one,
  // instead of leaking it inside the set.
  auto displaced = set_.add(b, 0);
  ASSERT_EQ(displaced, a);
  ASSERT_EQ(set_.acquire(0), b);
  ASSERT_EQ(set_.transports().size(), 1);

  // The displaced transport is no longer in the set.
  ASSERT_FALSE(set_.remove(a));
  ASSERT_TRUE(set_.remove(b));
  ASSERT_TRUE(set_.transports().empty());
}

TEST_F(TestTransportSet, ReAddSameTransportAtDifferentSlot) {
  auto a = createTransport();
  ASSERT_EQ(set_.add(a, 0), nullptr);
  ASSERT_EQ(set_.add(a, 1), nullptr);

  // The stale slot is cleared (no dangling iterator), the new slot is valid.
  ASSERT_EQ(set_.acquire(0), nullptr);
  ASSERT_EQ(set_.acquire(1), a);
  ASSERT_EQ(set_.transports().size(), 1);

  ASSERT_TRUE(set_.remove(a));
  ASSERT_EQ(set_.acquire(1), nullptr);
  ASSERT_TRUE(set_.transports().empty());
}

TEST_F(TestTransportSet, ReAddSameTransportAtSameSlot) {
  auto a = createTransport();
  ASSERT_EQ(set_.add(a, 0), nullptr);
  ASSERT_EQ(set_.add(a, 0), nullptr);
  ASSERT_EQ(set_.acquire(0), a);
  ASSERT_EQ(set_.transports().size(), 1);
}

TEST_F(TestTransportSet, FindAvailableSlot) {
  constexpr uint32_t kMaxConnections = 3;

  // All slots empty: pick the first one.
  auto slot = set_.findAvailableSlot(kMaxConnections);
  ASSERT_TRUE(slot.has_value());
  ASSERT_EQ(*slot, 0);

  auto a = createTransport();
  ASSERT_EQ(set_.add(a, 0), nullptr);
  slot = set_.findAvailableSlot(kMaxConnections);
  ASSERT_TRUE(slot.has_value());
  ASSERT_EQ(*slot, 1);

  auto b = createTransport();
  ASSERT_EQ(set_.add(b, 1), nullptr);
  auto c = createTransport();
  ASSERT_EQ(set_.add(c, 2), nullptr);

  // All slots hold valid transports.
  ASSERT_FALSE(set_.findAvailableSlot(kMaxConnections).has_value());

  // Removing one frees its slot again.
  ASSERT_TRUE(set_.remove(b));
  slot = set_.findAvailableSlot(kMaxConnections);
  ASSERT_TRUE(slot.has_value());
  ASSERT_EQ(*slot, 1);
}

TEST_F(TestTransportSet, DropAllAndCheckAll) {
  auto a = createTransport();
  auto b = createTransport();
  ASSERT_EQ(set_.add(a, 0), nullptr);
  ASSERT_EQ(set_.add(b, 1), nullptr);
  ASSERT_EQ(set_.dropAll(), 2);
  ASSERT_TRUE(set_.transports().empty());
  ASSERT_EQ(set_.acquire(0), nullptr);
  ASSERT_EQ(set_.acquire(1), nullptr);
}

TEST_F(TestTransportSet, ConnectionManagerPublishKeepsExistingValidTransport) {
  ConnectionManager::Config config;
  config.set_max_connections(1);
  ConnectionManager manager(config);

  auto first = createTransport();
  auto redundant = createTransport();
  ASSERT_EQ(manager.addOutcome(first, 0), first);
  ASSERT_EQ(manager.addOutcome(redundant, 0), first);
  ASSERT_FALSE(first->invalidated());
  ASSERT_TRUE(redundant->invalidated());
}

TEST_F(TestTransportSet, ConnectionManagerRejectsSlotRemovedByHotShrink) {
  ConnectionManager::Config config;
  config.set_max_connections(2);
  ConnectionManager manager(config);

  auto transport = createTransport();
  config.set_max_connections(1);
  ASSERT_EQ(manager.addOutcome(transport, 1), nullptr);
  ASSERT_TRUE(transport->invalidated());
}

TEST_F(TestTransportSet, AddressGroupReusesTransportAcrossNegotiationAddresses) {
  const Address firstAddr{0x0100007f, 8000, Address::RDMA};
  const Address secondAddr{0x0100007f, 8001, Address::RDMA};
  const AddressList forward{firstAddr, secondAddr};
  const AddressList reverse{secondAddr, firstAddr};
  ConnectionManager::Config config;
  ConnectionManager manager(config);

  auto first = Transport::create(firstAddr, ioWorker_, forward);
  auto redundant = Transport::create(secondAddr, ioWorker_, reverse);
  ASSERT_EQ(manager.addOutcome(first, 0), first);
  ASSERT_EQ(manager.addOutcome(redundant, 0), first);
  ASSERT_FALSE(first->invalidated());
  ASSERT_TRUE(redundant->invalidated());

  auto acquired = folly::coro::blockingWait(manager.acquire(reverse, ioWorker_, 1_s));
  ASSERT_OK(acquired);
  EXPECT_EQ(*acquired, first);
  EXPECT_EQ((*acquired)->serverAddr(), firstAddr);
  EXPECT_EQ((*acquired)->endpoint(), reverse);
  ASSERT_EQ(manager.snapshotOutcomeTransports().size(), 1);
}

TEST_F(TestTransportSet, OverlappingAddressGroupsAndSingletonRemainIndependent) {
  const Address firstAddr{0x0100007f, 8000, Address::RDMA};
  const Address secondAddr{0x0100007f, 8001, Address::RDMA};
  const Address thirdAddr{0x0100007f, 8002, Address::RDMA};
  const AddressList firstGroup{firstAddr, secondAddr};
  const AddressList otherGroup{firstAddr, thirdAddr};
  ConnectionManager::Config config;
  ConnectionManager manager(config);

  auto first = Transport::create(firstAddr, ioWorker_, firstGroup);
  auto other = Transport::create(firstAddr, ioWorker_, otherGroup);
  auto singleton = Transport::create(firstAddr, ioWorker_);
  ASSERT_EQ(manager.addOutcome(first, 0), first);
  ASSERT_EQ(manager.addOutcome(other, 0), other);
  ASSERT_EQ(manager.addOutcome(singleton, 0), singleton);
  EXPECT_EQ(manager.getReady(firstGroup, ioWorker_), first);
  EXPECT_EQ(manager.getReady(otherGroup, ioWorker_), other);
  EXPECT_EQ(manager.getReady(firstAddr, ioWorker_), singleton);
  ASSERT_EQ(manager.snapshotOutcomeTransports().size(), 3);

  // Dropping through an alias targets just groups containing that address.
  manager.dropConnections(secondAddr);
  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 2);
  for (const auto &ref : snapshot) {
    auto transport = manager.acquireOutcomeTransport(ref);
    ASSERT_NE(transport, nullptr);
    EXPECT_NE(transport, first);
  }
}

TEST_F(TestTransportSet, AddressGroupSlotsAreSharedAndRemovalChecksExactMembership) {
  const Address firstAddr{0x0100007f, 8000, Address::RDMA};
  const Address secondAddr{0x0100007f, 8001, Address::RDMA};
  const AddressList forward{firstAddr, secondAddr};
  const AddressList reverse{secondAddr, firstAddr};
  ConnectionManager::Config config;
  config.set_max_connections(2);
  ConnectionManager manager(config);

  auto first = Transport::create(firstAddr, ioWorker_, forward);
  auto standby = Transport::create(secondAddr, ioWorker_, reverse);
  auto redundant = Transport::create(secondAddr, ioWorker_, reverse);
  auto excess = Transport::create(firstAddr, ioWorker_, forward);
  ASSERT_EQ(manager.addOutcome(first, 0), first);
  ASSERT_EQ(manager.addOutcome(standby, 1), standby);
  ASSERT_EQ(manager.addOutcome(redundant, 0), first);
  ASSERT_EQ(manager.addOutcome(excess, 2), nullptr);
  ASSERT_TRUE(excess->invalidated());
  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 2);
  for (const auto &ref : snapshot) {
    auto transport = manager.acquireOutcomeTransport(ref);
    ASSERT_NE(transport, nullptr);
    EXPECT_EQ(ref.addr, transport->serverAddr());
    EXPECT_EQ(transport->endpoint(), forward);
  }

  manager.remove(first);
  for (const auto &ref : snapshot) {
    EXPECT_EQ(manager.acquireOutcomeTransport(ref), ref.transport.lock() == first ? nullptr : standby);
  }
  auto replacement = Transport::create(secondAddr, ioWorker_, reverse);
  ASSERT_EQ(manager.addOutcome(replacement, 0), replacement);
  EXPECT_EQ(manager.snapshotOutcomeTransports().size(), 2);
  for (const auto &ref : snapshot) {
    EXPECT_EQ(manager.acquireOutcomeTransport(ref), ref.transport.lock() == first ? nullptr : standby);
  }
}

TEST_F(TestTransportSet, AddressGroupCacheRejectsRetainedTransportAfterDropOrRemove) {
  const Address firstAddr{0x0100007f, 8000, Address::RDMA};
  const Address secondAddr{0x0100007f, 8001, Address::RDMA};
  const AddressList forward{firstAddr, secondAddr};
  const AddressList reverse{secondAddr, firstAddr};
  ConnectionManager::Config config;
  ConnectionManager manager(config);

  for (bool dropByAlias : {true, false}) {
    auto original = Transport::create(firstAddr, ioWorker_, forward);
    ASSERT_EQ(manager.addOutcome(original, 0), original);
    auto cached = folly::coro::blockingWait(manager.acquire(reverse, ioWorker_, 1_s));
    ASSERT_OK(cached);
    ASSERT_EQ(*cached, original);
    auto snapshot = manager.snapshotOutcomeTransports();
    ASSERT_EQ(snapshot.size(), 1);

    if (dropByAlias) {
      manager.dropConnections(secondAddr);
    } else {
      manager.remove(original);
    }
    ASSERT_FALSE(original->invalidated());
    ASSERT_FALSE(snapshot.front().transport.expired());
    ASSERT_EQ(manager.acquireOutcomeTransport(snapshot.front()), nullptr);

    auto replacement = Transport::create(secondAddr, ioWorker_, reverse);
    ASSERT_EQ(manager.addOutcome(replacement, 0), replacement);
    auto acquired = folly::coro::blockingWait(manager.acquire(forward, ioWorker_, 1_s));
    ASSERT_OK(acquired);
    EXPECT_EQ(*acquired, replacement);
    EXPECT_EQ(manager.acquireOutcomeTransport(snapshot.front()), nullptr);
    manager.dropConnections();
  }
}

TEST_F(TestTransportSet, ExactGroupMaintenanceIsolatesOverlappingEndpoints) {
  const Address firstAddr{0x0100007f, 8000, Address::RDMA};
  const Address secondAddr{0x0100007f, 8001, Address::RDMA};
  const Address thirdAddr{0x0100007f, 8002, Address::RDMA};
  const AddressList endpoint{firstAddr, secondAddr};
  const AddressList reversed{secondAddr, firstAddr};
  const AddressList overlapping{firstAddr, thirdAddr};

  for (bool expire : {false, true}) {
    ConnectionManager::Config config;
    ConnectionManager manager(config);
    auto original = Transport::create(firstAddr, ioWorker_, endpoint);
    auto other = Transport::create(firstAddr, ioWorker_, overlapping);
    auto singleton = Transport::create(firstAddr, ioWorker_);
    ASSERT_EQ(manager.addOutcome(original, 0), original);
    ASSERT_EQ(manager.addOutcome(other, 0), other);
    ASSERT_EQ(manager.addOutcome(singleton, 0), singleton);
    ASSERT_EQ(manager.getReady(endpoint, ioWorker_), original);
    ASSERT_EQ(manager.getReady(overlapping, ioWorker_), other);
    auto snapshot = manager.snapshotOutcomeTransports();
    ASSERT_EQ(snapshot.size(), 3);

    if (expire) {
      ASSERT_TRUE(original->expired(1_ns));
      manager.checkConnections(reversed, 1_ns);
    } else {
      manager.dropConnections(reversed);
    }
    EXPECT_EQ(manager.snapshotOutcomeTransports().size(), 2);
    EXPECT_EQ(manager.getReady(overlapping, ioWorker_), other);
    EXPECT_EQ(manager.getReady(firstAddr, ioWorker_), singleton);
    for (const auto &ref : snapshot) {
      auto transport = ref.transport.lock();
      EXPECT_EQ(manager.acquireOutcomeTransport(ref), transport == original ? nullptr : transport);
    }

    // A retained old transport must not survive in the cache after either kind
    // of removal, while unrelated overlapping groups remain pooled.
    ASSERT_FALSE(original->invalidated());
    auto replacement = Transport::create(secondAddr, ioWorker_, endpoint);
    ASSERT_EQ(manager.addOutcome(replacement, 0), replacement);
    EXPECT_EQ(manager.getReady(reversed, ioWorker_), replacement);
  }
}

TEST_F(TestTransportSet, NoOpMaintenanceKeepsPooledTCPConnections) {
  ConnectionManager::Config config;
  ConnectionManager manager(config);
  auto transport = createTransport();
  ASSERT_EQ(manager.addOutcome(transport, 0), transport);
  ASSERT_EQ(manager.getReady(transport->endpoint(), ioWorker_), transport);
  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 1);

  // An ordinary TCP request timeout only checks liveness: it must preserve the
  // usable connection and the exact snapshot, including across repeated checks.
  for (size_t i = 0; i < 3; ++i) {
    manager.checkConnections(transport->endpoint(), Duration::zero());
    manager.checkConnections(transport->serverAddr(), Duration::zero());
    manager.dropConnections(AddressList{});
    manager.checkConnections(AddressList{}, 1_ns);
    EXPECT_EQ(manager.getReady(transport->endpoint(), ioWorker_), transport);
    EXPECT_EQ(manager.acquireOutcomeTransport(snapshot.front()), transport);
  }
}

TEST_F(TestTransportSet, ConnectionManagerRetriesTcpTimeout) {
  SaturatedLoopbackListener listener;
  ASSERT_NO_FATAL_FAILURE(listener.start());
  ioWorkerConfig_.set_tcp_connect_timeout(50_ms);
  ASSERT_OK(ioWorker_.start("TimeoutRetry"));
  ConnectionManager::Config config;
  config.set_connect_retry_max_time(3_s);
  ConnectionManager manager(config);
  auto guard = folly::makeGuard([&] { manager.stopAndJoin(); });

  auto releaseAfterTimeout = [&]() -> CoTryTask<TransportPtr> {
    auto first = co_await manager.acquire(listener.address(), ioWorker_, 3_s, /*failFast=*/true);
    // Only open up the accept queue after the first attempt has completed. The
    // ordinary waiter must stay attached and obtain a fresh connection on retry.
    auto accepted = listener.releaseBacklog();
    EXPECT_TRUE(accepted.valid());
    co_return first;
  };
  auto [retried, first] =
      folly::coro::blockingWait(folly::coro::collectAll(manager.acquire(listener.address(), ioWorker_, 3_s),
                                                        folly::coro::co_invoke(releaseAfterTimeout))
                                    .scheduleOn(&connExecutor_)
                                    .start());
  ASSERT_ERROR(first, RPCCode::kConnectTimeout);
  ASSERT_OK(retried);
  ASSERT_EQ((*retried)->serverAddr(), listener.address());
}

TEST_F(TestTransportSet, ConnectionManagerRetryBudgetPreservesTcpTimeout) {
  SaturatedLoopbackListener listener;
  ASSERT_NO_FATAL_FAILURE(listener.start());
  ioWorkerConfig_.set_tcp_connect_timeout(50_ms);
  ASSERT_OK(ioWorker_.start("TimeoutBudget"));
  ConnectionManager::Config config;
  config.set_connect_retry_max_wait(50_ms);
  config.set_connect_retry_max_time(350_ms);
  ConnectionManager manager(config);
  auto guard = folly::makeGuard([&] { manager.stopAndJoin(); });

  auto begin = RelativeTime::now();
  // The fail-fast waiter captures the socket's original error; the ordinary
  // waiter remains pending until the retry budget (shorter than acquire) ends.
  auto [exhausted, first] = folly::coro::blockingWait(
      folly::coro::collectAll(manager.acquire(listener.address(), ioWorker_, 3_s),
                              manager.acquire(listener.address(), ioWorker_, 3_s, /*failFast=*/true))
          .scheduleOn(&connExecutor_)
          .start());
  ASSERT_ERROR(first, RPCCode::kConnectTimeout);
  ASSERT_ERROR(exhausted, RPCCode::kConnectTimeout);
  for (const auto *error : {&first.error(), &exhausted.error()}) {
    EXPECT_TRUE(error->message().starts_with("error: ")) << error->describe();
    EXPECT_NE(error->message().find("connect timed out after"), std::string_view::npos) << error->describe();
  }
  EXPECT_GE(RelativeTime::now() - begin, config.connect_retry_max_time());
}

TEST_F(TestTransportSet, OutcomeSnapshotIncludesEveryValidSlotAndExcludesIncome) {
  ConnectionManager::Config config;
  config.set_max_connections(3);
  ConnectionManager manager(config);

  auto first = createTransport();
  auto standby = createTransport();
  auto failed = createTransport();
  auto otherAddress = Transport::create(Address{0x0100007f, 8001, Address::TCP}, ioWorker_);
  auto incoming = Transport::create(Address{0, 0, Address::TCP}, ioWorker_);
  ASSERT_EQ(manager.addOutcome(first, 0), first);
  ASSERT_EQ(manager.addOutcome(standby, 1), standby);
  ASSERT_EQ(manager.addOutcome(failed, 2), failed);
  ASSERT_EQ(manager.addOutcome(otherAddress, 0), otherAddress);
  manager.addIncome(incoming);
  failed->invalidate(/*logError=*/false);

  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 3);
  std::set<TransportPtr> expected{first, standby, otherAddress};
  for (const auto &ref : snapshot) {
    auto transport = manager.acquireOutcomeTransport(ref);
    ASSERT_NE(transport, nullptr);
    ASSERT_EQ(ref.addr, transport->serverAddr());
    ASSERT_EQ(expected.erase(transport), 1);
  }
  ASSERT_TRUE(expected.empty());
  ASSERT_EQ(manager.acquireOutcomeTransport({incoming->serverAddr(), incoming}), nullptr);
  ASSERT_EQ(manager.acquireOutcomeTransport({failed->serverAddr(), failed}), nullptr);
}

TEST_F(TestTransportSet, OutcomeSnapshotDoesNotKeepDroppedConnectionsAlive) {
  ConnectionManager::Config config;
  ConnectionManager manager(config);

  auto outgoing = createTransport();
  auto addr = outgoing->serverAddr();
  ASSERT_EQ(manager.addOutcome(outgoing, 0), outgoing);
  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 1);
  outgoing.reset();
  ASSERT_FALSE(snapshot.front().transport.expired());

  manager.dropConnections(addr);
  ASSERT_TRUE(snapshot.front().transport.expired());
  ASSERT_EQ(manager.acquireOutcomeTransport(snapshot.front()), nullptr);
  ASSERT_TRUE(manager.snapshotOutcomeTransports().empty());
}

TEST_F(TestTransportSet, OutcomeSnapshotRejectsDroppedAndReplacedTransport) {
  ConnectionManager::Config config;
  ConnectionManager manager(config);

  auto original = createTransport();
  ASSERT_EQ(manager.addOutcome(original, 0), original);
  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 1);
  ASSERT_EQ(manager.acquireOutcomeTransport(snapshot.front()), original);

  manager.dropConnections();
  // Other users can keep a dropped transport alive and it need not be invalidated.
  ASSERT_FALSE(original->invalidated());
  ASSERT_FALSE(snapshot.front().transport.expired());
  ASSERT_EQ(manager.acquireOutcomeTransport(snapshot.front()), nullptr);

  auto replacement = createTransport();
  ASSERT_EQ(manager.addOutcome(replacement, 0), replacement);
  ASSERT_EQ(manager.acquireOutcomeTransport(snapshot.front()), nullptr);
  auto current = manager.snapshotOutcomeTransports();
  ASSERT_EQ(current.size(), 1);
  ASSERT_EQ(manager.acquireOutcomeTransport(current.front()), replacement);
}

TEST_F(TestTransportSet, OutcomeSnapshotAndDropLeaveIncomeConnectionsOwned) {
  ConnectionManager::Config config;
  ConnectionManager manager(config);

  auto outgoing = createTransport();
  auto incoming = Transport::create(Address{0, 0, Address::TCP}, ioWorker_);
  std::weak_ptr<Transport> weakIncoming = incoming;
  ASSERT_EQ(manager.addOutcome(outgoing, 0), outgoing);
  manager.addIncome(std::move(incoming));
  auto snapshot = manager.snapshotOutcomeTransports();
  ASSERT_EQ(snapshot.size(), 1);
  outgoing.reset();

  manager.dropConnections();
  ASSERT_TRUE(snapshot.front().transport.expired());
  ASSERT_FALSE(weakIncoming.expired());
  ASSERT_TRUE(manager.snapshotOutcomeTransports().empty());

  manager.dropConnections(/*dropAll=*/true, /*dropIncome=*/true);
  ASSERT_TRUE(weakIncoming.expired());
}

}  // namespace
}  // namespace hf3fs::net::test
