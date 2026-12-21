#include <algorithm>
#include <array>
#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <functional>
#include <gtest/gtest.h>
#include <infiniband/verbs.h>
#include <iterator>
#include <limits>
#include <map>
#include <set>

#include "common/net/Client.h"
#include "common/net/Listener.h"
#include "common/net/Server.h"
#include "common/net/ib/IBConnect.h"
#include "common/net/ib/IBConnectService.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"
#include "common/serde/ClientContext.h"
#include "common/serde/Echo.h"
#include "common/utils/Address.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

using namespace std::chrono_literals;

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

// ===== rdmaNicId =====

TEST(TestRdmaNicId, Basics) {
  ASSERT_EQ(rdmaNicId("", 1), 0);
  ASSERT_NE(rdmaNicId("mlx5_0", 1), 0);
  ASSERT_NE(rdmaNicId("mlx5_0", 1), rdmaNicId("mlx5_1", 1));
  ASSERT_NE(rdmaNicId("mlx5_0", 1), rdmaNicId("mlx5_0", 2));
  ASSERT_EQ(rdmaNicId("mlx5_0", 1), rdmaNicId("mlx5_0", 1));
}

// ===== Path health tracking =====

TEST(TestPathHealth, SuppressionCooldownAndVersion) {
  IBSocketRuntime runtime;
  Address addr{0x0100007f, 8000, Address::RDMA};
  auto nicA = rdmaNicId("mlx5_0", 1);
  auto nicB = rdmaNicId("mlx5_1", 1);

  ASSERT_FALSE(runtime.isPathSuppressed(addr, nicA, 5_s));
  auto version = runtime.pathHealthVersion.load();

  runtime.markPathFailure(addr, nicA);
  ASSERT_GT(runtime.pathHealthVersion.load(), version);
  ASSERT_TRUE(runtime.isPathSuppressed(addr, nicA, 5_s));
  ASSERT_FALSE(runtime.isPathSuppressed(addr, nicB, 5_s));

  // Cooldown expiry.
  ASSERT_FALSE(runtime.isPathSuppressed(addr, nicA, Duration::zero()));
  std::this_thread::sleep_for(50ms);
  ASSERT_FALSE(runtime.isPathSuppressed(addr, nicA, 10_ms));
  ASSERT_TRUE(runtime.isPathSuppressed(addr, nicA, 5_s));

  // Success clears the state and bumps the version.
  version = runtime.pathHealthVersion.load();
  runtime.markPathSuccess(addr, nicA);
  ASSERT_GT(runtime.pathHealthVersion.load(), version);
  ASSERT_FALSE(runtime.isPathSuppressed(addr, nicA, 5_s));

  // Clearing an unknown path does not bump the version.
  version = runtime.pathHealthVersion.load();
  runtime.markPathSuccess(addr, nicB);
  ASSERT_EQ(runtime.pathHealthVersion.load(), version);

  // Invalid inputs are no-ops.
  runtime.markPathFailure(Address{}, nicA);
  runtime.markPathFailure(addr, 0);
  ASSERT_EQ(runtime.pathHealthVersion.load(), version);
}

// ===== selectDevice striping & suppression =====

std::map<uint8_t, std::vector<IBDeviceInfo>> activePortsByLinkLayer() {
  std::map<uint8_t, std::vector<IBDeviceInfo>> portsByLinkLayer;
  for (const auto &dev : IBDevice::all()) {
    for (const auto &[number, port] : dev->ports()) {
      auto attr = port.attr.rlock();
      if (attr->state == IBV_PORT_ACTIVE) {
        IBDeviceInfo::PortInfo info{number, {port.zones.begin(), port.zones.end()}, attr->link_layer};
        portsByLinkLayer[attr->link_layer].push_back({dev->id(), dev->name(), {std::move(info)}});
      }
    }
  }
  return portsByLinkLayer;
}

class TestPathAwareSelect : public SetupIB {
 protected:
  static uint8_t localLinkLayer() {
    auto &localDev = *IBDevice::all().front();
    auto &[localPortNum, localPort] = *localDev.ports().begin();
    return localPort.attr.rlock()->link_layer;
  }

  static IBDeviceInfo genDevice(uint8_t dev, std::string name, uint8_t linklayer) {
    auto port = IBDeviceInfo::PortInfo{1, {"unknown"}, linklayer};
    return IBDeviceInfo{dev, std::move(name), {port}};
  }
};

TEST(TestPathHealth, PoolIdentityIncludesAffinityButNegotiationDoesNot) {
  AddressList host{Address(0x7f000001, 8000, Address::RDMA)};
  auto gpu0 = host;
  auto gpu1 = host;
  gpu0.affinity = {3, 1};
  gpu1.affinity = {3, 2};
  std::unordered_set<AddressList> endpoints{host, gpu0, gpu1};
  EXPECT_EQ(endpoints.size(), 3);
  EXPECT_EQ(host.tcp(), gpu0.tcp());
  EXPECT_EQ(host.tcp(), gpu1.tcp());
  EXPECT_NE(IBSocketRuntime::slotKey(gpu0, 1), IBSocketRuntime::slotKey(gpu1, 1));
}

TEST_F(TestPathAwareSelect, NeverFallbackToUnregisteredDevice) {
  IBQueryRsp rsp{{genDevice(0, "mock_a", localLinkLayer())}};
  RDMAPathPreference preference;
  preference.affinity = {0, 0};
  EXPECT_FALSE(rsp.selectDevices("none", 0, 0, 2, {}, preference));
  for (const auto &device : IBDevice::all()) {
    auto bit = RDMAAffinity::bit(device->id());
    preference.affinity = {bit, bit};
    auto matches = rsp.selectDevices("one", 0, 1, 2, [](auto) { return true; }, preference);
    if (!matches) continue;  // Link layer or zone mismatch.
    for (const auto &match : *matches) EXPECT_EQ(match.localDev->id(), device->id());
  }
}

TEST_F(TestPathAwareSelect, SlotStriping) {
  auto ll = localLinkLayer();
  ASSERT_TRUE(ll == IBV_LINK_LAYER_INFINIBAND || ll == IBV_LINK_LAYER_ETHERNET);

  IBQueryRsp rsp;
  rsp.devices.push_back(genDevice(0, "mock_a", ll));
  rsp.devices.push_back(genDevice(1, "mock_b", ll));

  // Adjacent slots (same base) target distinct remote NICs.
  for (uint64_t base = 0; base < 4; ++base) {
    auto m0 = rsp.selectDevice("test", base, 0);
    auto m1 = rsp.selectDevice("test", base, 1);
    ASSERT_OK(m0);
    ASSERT_OK(m1);
    ASSERT_NE(m0->remoteDevName, m1->remoteDevName);
    // The mapping is deterministic.
    auto m0Again = rsp.selectDevice("test", base, 0);
    ASSERT_OK(m0Again);
    ASSERT_EQ(m0->remoteDevName, m0Again->remoteDevName);
    ASSERT_EQ(m0->remotePort, m0Again->remotePort);
  }
}

TEST_F(TestPathAwareSelect, SuppressionSkipsFailedNic) {
  auto ll = localLinkLayer();
  IBQueryRsp rsp;
  rsp.devices.push_back(genDevice(0, "mock_a", ll));
  rsp.devices.push_back(genDevice(1, "mock_b", ll));

  auto nicA = rdmaNicId("mock_a", 1);
  auto nicB = rdmaNicId("mock_b", 1);

  // Suppressing one NIC diverts every slot to the other.
  for (uint32_t slot = 0; slot < 4; ++slot) {
    auto match = rsp.selectDevice("test", 0, slot, [&](uint64_t nic) { return nic == nicA; });
    ASSERT_OK(match);
    ASSERT_EQ(match->remoteDevName, "mock_b");

    match = rsp.selectDevice("test", 0, slot, [&](uint64_t nic) { return nic == nicB; });
    ASSERT_OK(match);
    ASSERT_EQ(match->remoteDevName, "mock_a");
  }

  // All NICs suppressed: fall back to the slot's target instead of failing.
  auto m0 = rsp.selectDevice("test", 0, 0, [](uint64_t) { return true; });
  auto m1 = rsp.selectDevice("test", 0, 1, [](uint64_t) { return true; });
  ASSERT_OK(m0);
  ASSERT_OK(m1);
  ASSERT_NE(m0->remoteDevName, m1->remoteDevName);
}

TEST_F(TestPathAwareSelect, SingleRemoteNicAllowsDistinctLocalPorts) {
  for (const auto &[linkLayer, ports] : activePortsByLinkLayer()) {
    if (ports.size() < 2) continue;

    IBQueryRsp response{{genDevice(0, "single_peer_port", linkLayer)}};
    std::set<std::string> zones;
    for (const auto &device : ports) {
      const auto &portZones = device.ports.front().zones;
      zones.insert(portZones.begin(), portZones.end());
    }
    auto &remotePort = response.devices.front().ports.front();
    remotePort.zones.assign(zones.begin(), zones.end());

    auto matches = response.selectDevices("test", /*base=*/0, /*slot=*/0, /*maxMatches=*/2);
    ASSERT_OK(matches);
    ASSERT_EQ(matches->size(), 2);
    EXPECT_EQ(matches->front().remoteNicId(), rdmaNicId("single_peer_port", remotePort.port));
    EXPECT_EQ(matches->back().remoteNicId(), matches->front().remoteNicId());
    EXPECT_NE(matches->back().localNicId(), matches->front().localNicId());
    return;
  }
  GTEST_SKIP() << "needs two active local RDMA ports of the same link layer";
}

TEST_F(TestPathAwareSelect, PrefersDistinctRemoteNicOverDistinctLocalDevice) {
  for (const auto &[linkLayer, ports] : activePortsByLinkLayer()) {
    auto first = std::adjacent_find(ports.begin(), ports.end(), [](const auto &left, const auto &right) {
      return left.dev == right.dev && !left.ports.front().zones.empty() && !right.ports.front().zones.empty();
    });
    if (first == ports.end()) continue;
    auto other = std::ranges::find_if(ports, [&](const auto &port) {
      return port.dev != first->dev && !port.ports.front().zones.empty();
    });
    if (other == ports.end()) continue;

    IBQueryRsp response{{genDevice(0, "peer_first", linkLayer), genDevice(1, "peer_second", linkLayer)}};
    auto remoteFirst = rdmaNicId("peer_first", 1);
    auto remoteSecond = rdmaNicId("peer_second", 1);
    auto localId = [](const IBDeviceInfo &port) { return rdmaNicId(port.dev_name, port.ports.front().port); };
    const RDMAPath primary{localId(*first), remoteFirst};
    const RDMAPath sameDeviceStandby{localId(*std::next(first)), remoteSecond};
    const RDMAPath otherDeviceStandby{localId(*other), remoteSecond};
    const std::array allowed{primary, sameDeviceStandby, RDMAPath{otherDeviceStandby.localNic, remoteFirst}};

    std::set<std::string> zones;
    for (const auto &port : ports) {
      const auto &portZones = port.ports.front().zones;
      zones.insert(portZones.begin(), portZones.end());
    }
    for (auto &remote : response.devices) {
      remote.ports.front().zones.assign(zones.begin(), zones.end());
    }

    std::vector<IBQueryRsp::Match> ibMatches, roceMatches;
    response.findMatchDevices("test", ibMatches, roceMatches, /*checkZone=*/true);
    const auto &compatible = linkLayer == IBV_LINK_LAYER_INFINIBAND ? ibMatches : roceMatches;
    std::vector<RDMAPath> excluded;
    for (const auto &match : compatible) {
      if (std::ranges::find(allowed, match.path()) == allowed.end()) {
        excluded.push_back(match.path());
      }
    }

    RDMAPathPreference preference;
    preference.preferredRemoteNic = remoteFirst;
    for (uint64_t base = 0; base < compatible.size(); ++base) {
      auto matches = response.selectDevices("test", base, 0, 2, {}, preference, excluded);
      ASSERT_OK(matches);
      ASSERT_EQ(matches->size(), 2);
      if (matches->front().path() != primary) continue;

      EXPECT_EQ(matches->back().path(), sameDeviceStandby);
      std::erase(excluded, otherDeviceStandby);
      auto diverse = response.selectDevices("test", base, 0, 2, {}, preference, excluded);
      ASSERT_OK(diverse);
      ASSERT_EQ(diverse->size(), 2);
      EXPECT_EQ(diverse->back().path(), otherDeviceStandby);
      return;
    }
    FAIL() << "could not select the intended primary path";
  }
  GTEST_SKIP() << "needs an active dual-port RDMA device and a second device of the same link layer";
}

// ===== Connection acquisition retry policy =====

class FailingIBQueryService : public serde::ServiceWrapper<FailingIBQueryService, IBConnect> {
 public:
  FailingIBQueryService(const IBSocket::Config &config, IOWorker &ioWorker, Status error, size_t failures)
      : error_(std::move(error)),
        failures_(failures),
        service_(
            config,
            [&ioWorker](auto socket) { ASSERT_OK(ioWorker.addIBSocket(std::move(socket))); },
            [] { return 5_s; }) {}

  CoTryTask<IBQueryRsp> query(serde::CallContext &ctx, const IBQueryReq &req) {
    if (queries_.fetch_add(1) < failures_) {
      // An OK injection produces the real query response for a peer whose
      // devices currently have no active ports, rather than an RPC error.
      if (error_.isOK()) {
        co_return IBQueryRsp{};
      }
      co_return makeError(error_);
    }
    co_return co_await service_.query(ctx, req);
  }

  CoTryTask<IBConnectRsp> connect(serde::CallContext &ctx, const IBConnectReq &req) {
    co_return co_await service_.connect(ctx, req);
  }

  size_t queries() const { return queries_.load(); }

 private:
  const Status error_;
  const size_t failures_;
  std::atomic<size_t> queries_{0};
  IBConnectService service_;
};

class TestRDMAConnectionPolicy : public SetupIB {
 protected:
  void start(const Status &error, size_t failuresBeforeRecovery, size_t recoveringAddress = 0) {
    serverConfig_.set_groups_length(2);
    for (size_t i = 0; i < 2; ++i) {
      serverConfig_.groups(i).set_network_type(Address::TCP);
    }
    server_ = std::make_unique<Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    // Fault injection follows canonical address order, not the random listener ports.
    std::sort(groupIndices_.begin(), groupIndices_.end(), [&](size_t lhs, size_t rhs) {
      return uint64_t(server_->groups()[lhs]->addressList().front()) <
             uint64_t(server_->groups()[rhs]->addressList().front());
    });
    for (size_t i = 0; i < 2; ++i) {
      auto groupIndex = groupIndices_[i];
      auto &group = *server_->groups()[groupIndex];
      services_[i] = std::make_shared<FailingIBQueryService>(
          serverConfig_.groups(groupIndex).io_worker().ibsocket(),
          group.ioWorker(),
          error,
          i == recoveringAddress ? failuresBeforeRecovery : std::numeric_limits<size_t>::max());
      ASSERT_OK(group.addSerdeService(std::shared_ptr(services_[i]), Address::TCP));
    }
    ASSERT_OK(server_->start());

    clientConfig_.connection_probe().set_enabled(false);
    clientConfig_.io_worker().transport_pool().set_max_connections(1);
    clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(5_s);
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

  Address address(size_t index) const {
    const auto &addr = server_->groups()[groupIndices_[index]]->addressList().front();
    return Address{addr.ip, addr.port, Address::RDMA};
  }

  Client::Config clientConfig_;
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::unique_ptr<Client> client_;
  std::array<size_t, 2> groupIndices_{0, 1};
  std::array<std::shared_ptr<FailingIBQueryService>, 2> services_;
};

TEST_F(TestRDMAConnectionPolicy, RetriesRefusedTCPNegotiationUntilTimeout) {
  ASSERT_NO_FATAL_FAILURE(start(Status(RPCCode::kRequestRefused, "unused negotiation error"), 0));
  auto addr = address(0);
  server_->stopAndJoin();
  clientConfig_.io_worker().set_rdma_connect_timeout(100_ms);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(350_ms);

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addr, 3_s));
  // The inner TCP acquire retries ECONNREFUSED, so each RDMA negotiation attempt
  // now reaches its acquire timeout instead of returning the first refusal.
  ASSERT_ERROR(result, RPCCode::kConnectTimeout);
  ASSERT_EQ(result.error().message(), "acquire connection timed out");
  ASSERT_GE(RelativeTime::now() - begin, 350_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_EQ(services_[0]->queries(), 0);
}

TEST_F(TestRDMAConnectionPolicy, EmptyQueryRecovers) {
  ASSERT_NO_FATAL_FAILURE(start(Status::OK, 1));
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(address(0), 5_s));
  ASSERT_OK(result);
  ASSERT_EQ((*result)->serverAddr(), address(0));
  // The empty query must be evicted from the cache so recovery can be observed.
  ASSERT_EQ(services_[0]->queries(), 2);
}

TEST_F(TestRDMAConnectionPolicy, MultipleAddressesRetryEmptyQuery) {
  ASSERT_NO_FATAL_FAILURE(start(Status::OK, 1));
  auto result =
      folly::coro::blockingWait(client_->ioWorker().acquireTransport(AddressList{address(0), address(1)}, 5_s));
  ASSERT_OK(result);
  ASSERT_EQ((*result)->serverAddr(), address(0));
  ASSERT_EQ(services_[0]->queries(), 2);
  ASSERT_EQ(services_[1]->queries(), 1);
}

TEST_F(TestRDMAConnectionPolicy, EmptyQueryRetriesUntilBudgetExpires) {
  ASSERT_NO_FATAL_FAILURE(start(Status::OK, std::numeric_limits<size_t>::max()));
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(350_ms);
  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(address(0), 5_s));
  ASSERT_ERROR(result, RPCCode::kIBDeviceNotFound);
  ASSERT_NE(result.error().message().find("active port"), std::string_view::npos);
  ASSERT_GE(RelativeTime::now() - begin, 350_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_GT(services_[0]->queries(), 1);
}

class TestRDMAConnectionRetry : public TestRDMAConnectionPolicy, public ::testing::WithParamInterface<status_code_t> {};

TEST_P(TestRDMAConnectionRetry, SingleAddressRecovers) {
  ASSERT_NO_FATAL_FAILURE(start(Status(GetParam(), "temporary RDMA negotiation failure"), 1));
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(address(0), 5_s));
  ASSERT_OK(result);
  ASSERT_EQ((*result)->serverAddr(), address(0));
  ASSERT_EQ(services_[0]->queries(), 2);
  ASSERT_EQ(services_[1]->queries(), 0);
}

TEST_P(TestRDMAConnectionRetry, MultipleAddressesRetryFailedAddress) {
  ASSERT_NO_FATAL_FAILURE(start(Status(GetParam(), "temporary RDMA negotiation failure"), 1));
  // Both addresses fail in the first round; only retrying the first can succeed.
  auto result =
      folly::coro::blockingWait(client_->ioWorker().acquireTransport(AddressList{address(0), address(1)}, 5_s));
  ASSERT_OK(result);
  ASSERT_EQ((*result)->serverAddr(), address(0));
  ASSERT_EQ(services_[0]->queries(), 2);
  ASSERT_EQ(services_[1]->queries(), 1);
}

TEST_P(TestRDMAConnectionRetry, RetryBudgetPreservesLastError) {
  Status expected(GetParam(), "temporary RDMA negotiation failure");
  ASSERT_NO_FATAL_FAILURE(start(expected, std::numeric_limits<size_t>::max()));
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(350_ms);
  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(address(0), 5_s));
  ASSERT_ERROR(result, expected.code());
  ASSERT_EQ(result.error().message(), expected.message());
  ASSERT_GE(RelativeTime::now() - begin, 350_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_GT(services_[0]->queries(), 1);
}

INSTANTIATE_TEST_SUITE_P(TransientErrors,
                         TestRDMAConnectionRetry,
                         ::testing::Values(RPCCode::kRequestRefused,
                                           RPCCode::kConnectFailed,
                                           RPCCode::kConnectRetryable,
                                           RPCCode::kIBDeviceNotFound,
                                           RPCCode::kIBOpenPortFailed));

class TestRDMAPermanentConnectionFailure : public TestRDMAConnectionPolicy,
                                           public ::testing::WithParamInterface<status_code_t> {};

TEST_P(TestRDMAPermanentConnectionFailure, SingleAddressReturnsOriginalError) {
  Status expected(GetParam(), "permanent RDMA negotiation failure");
  ASSERT_NO_FATAL_FAILURE(start(expected, std::numeric_limits<size_t>::max()));
  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(address(0), 5_s));
  ASSERT_ERROR(result, expected.code());
  ASSERT_EQ(result.error().message(), expected.message());
  ASSERT_LT(RelativeTime::now() - begin, 1_s);
  std::this_thread::sleep_for(250ms);
  ASSERT_EQ(services_[0]->queries(), 1);
  ASSERT_EQ(services_[1]->queries(), 0);
}

TEST_P(TestRDMAPermanentConnectionFailure, MultipleAddressesReturnOriginalError) {
  Status expected(GetParam(), "permanent RDMA negotiation failure");
  ASSERT_NO_FATAL_FAILURE(start(expected, std::numeric_limits<size_t>::max()));
  auto begin = RelativeTime::now();
  auto result =
      folly::coro::blockingWait(client_->ioWorker().acquireTransport(AddressList{address(0), address(1)}, 5_s));
  ASSERT_ERROR(result, expected.code());
  ASSERT_EQ(result.error().message(), expected.message());
  ASSERT_LT(RelativeTime::now() - begin, 1_s);
  std::this_thread::sleep_for(250ms);
  ASSERT_EQ(services_[0]->queries(), 1);
  ASSERT_EQ(services_[1]->queries(), 1);
}

INSTANTIATE_TEST_SUITE_P(PermanentErrors,
                         TestRDMAPermanentConnectionFailure,
                         ::testing::Values(RPCCode::kIBDeviceNotInitialized,
                                           RPCCode::kInvalidAddr,
                                           StatusCode::kInvalidArg,
                                           StatusCode::kInvalidConfig));

TEST_F(TestRDMAConnectionPolicy, TCPRetryExhaustionStillAllowsSiblingAddress) {
  ASSERT_NO_FATAL_FAILURE(start(Status(RPCCode::kRequestRefused, "unused negotiation error"), 0, 1));
  AddressList addrs{address(1), address(0)};
  // The first canonical address must fail before its healthy sibling is tried.
  server_->groups()[groupIndices_[0]]->stopAndJoin();
  clientConfig_.io_worker().transport_pool().set_failover_slice(4_s);
  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(client_->ioWorker().acquireTransport(addrs, 5_s));
  ASSERT_OK(result);
  ASSERT_EQ((*result)->serverAddr(), address(1));
  ASSERT_GE(RelativeTime::now() - begin, 200_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addrs[0]));
  ASSERT_EQ(services_[0]->queries(), 0);
  ASSERT_EQ(services_[1]->queries(), 1);
}

TEST_F(TestRDMAConnectionPolicy, MultipleAddressesPropagateTCPRetryExhaustion) {
  ASSERT_NO_FATAL_FAILURE(start(Status(RPCCode::kRequestRefused, "unused negotiation error"), 0));
  AddressList addrs{address(0), address(1)};
  ASSERT_NE(addrs[0], addrs[1]);
  server_->stopAndJoin();
  clientConfig_.io_worker().transport_pool().set_failover_slice(4_s);

  auto ctx = client_->serdeCtx(addrs);
  serde::echo::Message request;
  request.str = "failed RDMA negotiation on all addresses";
  UserRequestOptions options;
  options.timeout = 5_s;
  options.sendRetryTimes = 0;

  auto begin = RelativeTime::now();
  auto result = folly::coro::blockingWait(serde::echo::Service<>::echo(ctx, request, &options));
  ASSERT_ERROR(result, RPCCode::kConnectFailed);
  ASSERT_NE(result.error().message().find("Socket not open"), std::string_view::npos);
  ASSERT_NE(result.error().message().find("Connection refused"), std::string_view::npos);
  // Each address exhausts its three TCP attempts once. The outer RDMA acquire
  // must retain the exhausted status and return without starting another round.
  ASSERT_GE(RelativeTime::now() - begin, 400_ms);
  ASSERT_LT(RelativeTime::now() - begin, 2_s);
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addrs[0]));
  ASSERT_TRUE(client_->ioWorker().addressSuppressed(addrs[1]));
}

// ===== E2E: multi-NIC connections with path failover =====

class TestRDMAPathFailoverE2E : public SetupIB {
 protected:
  static size_t activeNicCount() {
    size_t count = 0;
    for (const auto &dev : IBDevice::all()) {
      for (const auto &[portNum, port] : dev->ports()) {
        if (port.attr.rlock()->state == IBV_PORT_ACTIVE) {
          ++count;
        }
      }
    }
    return count;
  }

  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::RDMA);
    server_ = std::make_unique<Server>(serverConfig_);
    server_->addSerdeService(std::make_unique<EchoServiceImpl>());
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    clientConfig_.io_worker().transport_pool().set_max_connections(2);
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

  // Wait until the path of `nic` is suppressed (marking is asynchronous).
  bool waitPathSuppressed(Address addr, uint64_t nic, Duration timeout = 2_s) {
    auto deadline = RelativeTime::now() + timeout;
    auto &runtime = client_->ioWorker().ibsocketRuntime();
    while (RelativeTime::now() < deadline) {
      if (runtime.isPathSuppressed(addr, nic, 60_s)) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  Client::Config clientConfig_;
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::unique_ptr<Client> client_;
};

TEST_F(TestRDMAPathFailoverE2E, PrefillsStandbyConnections) {
  if (activeNicCount() < 2) {
    GTEST_SKIP() << "needs at least two active local RDMA NICs";
  }
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    // The first acquire triggers the connect loop, which prefills the second slot in
    // the background (slot -> NIC striping puts it on a different remote NIC).
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);

    // Repeated acquires (random slot) should observe two pooled connections on two
    // distinct remote NICs, without any failure being involved.
    std::set<uint64_t> nics;
    auto deadline = RelativeTime::now() + Duration(5_s);
    while (nics.size() < 2 && RelativeTime::now() < deadline) {
      auto next = co_await ioWorker.acquireTransport(addr, 1_s);
      CO_ASSERT_OK(next);
      nics.insert((*next)->ibSocket()->remoteNicId());
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_EQ(nics.size(), 2);
  }));
}

TEST_F(TestRDMAPathFailoverE2E, PrefillStopsAfterRetryBudget) {
  clientConfig_.io_worker().transport_pool().set_max_connections(2);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(300_ms);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_wait(100_ms);
  clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(100_ms);
  serverConfig_.groups(0).io_worker().ibsocket().set_max_accepted_connections(1);

  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);

    std::set<Transport *> transports;
    auto initialDeadline = RelativeTime::now() + Duration(500_ms);
    while (RelativeTime::now() < initialDeadline) {
      auto next = co_await ioWorker.acquireTransport(addr, 1_s);
      CO_ASSERT_OK(next);
      transports.insert(next->get());
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_EQ(transports.size(), 1);

    // Wait for the prefill retry budget to expire, then allow the standby server-side
    // connection. A deadline-free retry loop would establish slot 1 now.
    co_await folly::coro::sleep(500ms);
    serverConfig_.groups(0).io_worker().ibsocket().set_max_accepted_connections(2);

    auto observeDeadline = RelativeTime::now() + Duration(500_ms);
    while (RelativeTime::now() < observeDeadline) {
      auto next = co_await ioWorker.acquireTransport(addr, 1_s);
      CO_ASSERT_OK(next);
      transports.insert(next->get());
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_EQ(transports.size(), 1);
  }));
}

TEST_F(TestRDMAPathFailoverE2E, FailoverToAnotherNic) {
  if (activeNicCount() < 2) {
    GTEST_SKIP() << "needs at least two active local RDMA NICs";
  }
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    // First connection lands on some remote NIC.
    auto result0 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result0);
    auto t0 = *result0;
    auto nic0 = t0->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic0, 0);

    // Simulate a remote NIC failure: suppress its path. Acquire never blocks: it
    // returns a valid pooled transport immediately (possibly the suspect one while
    // the standby connection on another NIC is still being established).
    runtime.markPathFailure(addr, nic0);
    auto result1 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result1);
    CO_ASSERT_FALSE((*result1)->invalidated());

    // Once the standby connection (prefill or background repair) is pooled, acquires
    // prefer it over the suppressed path, and t0 stays untouched.
    uint64_t nic1 = 0;
    auto deadline = RelativeTime::now() + Duration(5_s);
    while (nic1 == 0 && RelativeTime::now() < deadline) {
      auto next = co_await ioWorker.acquireTransport(addr, 1_s);
      CO_ASSERT_OK(next);
      if (auto nic = (*next)->ibSocket()->remoteNicId(); nic != nic0) {
        nic1 = nic;
      }
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_NE(nic1, 0);
    CO_ASSERT_NE(nic1, nic0);
    CO_ASSERT_FALSE(t0->invalidated());

    // While the path is suppressed, acquires stick to the healthy connection.
    for (int i = 0; i < 8; ++i) {
      auto result = co_await ioWorker.acquireTransport(addr, 5_s);
      CO_ASSERT_OK(result);
      CO_ASSERT_NE((*result)->ibSocket()->remoteNicId(), nic0);
    }

    // Path recovers: both connections are usable again.
    runtime.markPathSuccess(addr, nic0);
    auto result2 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result2);
  }));
}

TEST_F(TestRDMAPathFailoverE2E, TransportFailureMarksPath) {
  if (activeNicCount() < 2) {
    GTEST_SKIP() << "needs at least two active local RDMA NICs";
  }
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result0 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result0);
    auto t0 = *result0;
    auto nic0 = t0->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic0, 0);

    // A genuine transport failure marks the path as failed...
    t0->invalidate();
    CO_ASSERT_TRUE(waitPathSuppressed(addr, nic0));

    // ...and the next acquire immediately gets a connection over another NIC.
    auto result1 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result1);
    auto t1 = *result1;
    CO_ASSERT_NE(t1->ibSocket()->remoteNicId(), nic0);

    // RPC still works after the failover.
    auto ctx = client_->serdeCtx(addr);
    Echo<> echo;
    EchoReq req;
    req.val = "foo";
    auto rsp = co_await echo.echo(ctx, req);
    CO_ASSERT_OK(rsp);
    CO_ASSERT_EQ(rsp->val, "foo");

    bool restored = false;
    auto deadline = RelativeTime::now() + Duration(5_s);
    while (!restored && RelativeTime::now() < deadline) {
      auto next = co_await ioWorker.acquireTransport(addr, 1_s);
      CO_ASSERT_OK(next);
      restored = next->get() != t0.get() && next->get() != t1.get();
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_TRUE(restored);
  }));
}

// The TCP listener and both physical ports stay up. Each local port connects to
// the peer on its own fabric, so the test works on hosts with separate RoCE rails.
class LocalPortFailoverService : public serde::ServiceWrapper<LocalPortFailoverService, IBConnect> {
 public:
  enum class Fault { None, FirstLocalPort, CrossedPorts, PrefillPair, StaleDeviceQuery };

  LocalPortFailoverService(const IBSocket::Config &config,
                           IOWorker &ioWorker,
                           IBQueryRsp peers,
                           Fault fault,
                           std::function<void()> onAlternate,
                           uint64_t firstLocalNic)
      : peers_(std::move(peers)),
        fault_(fault),
        onAlternate_(std::move(onAlternate)),
        firstLocalNic_(firstLocalNic),
        service_(
            config,
            [&ioWorker](auto socket) { ASSERT_OK(ioWorker.addIBSocket(std::move(socket))); },
            [] { return 1_s; }) {}

  CoTryTask<IBQueryRsp> query(serde::CallContext &, const IBQueryReq &) {
    if (fault_ == Fault::StaleDeviceQuery && queries_.fetch_add(1) == 0) {
      auto stale = peers_;
      stale.devices[0].dev_name = "stale_port";
      stale.devices[1].dev_name = "refusing_port";
      co_return stale;
    }
    co_return peers_;
  }

  CoTryTask<IBConnectRsp> connect(serde::CallContext &ctx, const IBConnectReq &req) {
    if (fault_ == Fault::StaleDeviceQuery) {
      if (req.target_devname == "stale_port") {
        ++stalePortErrors_;
        allowAlternate_.post();
        co_return makeError(RPCCode::kIBOpenPortFailed, "stale remote port");
      }
      if (req.target_devname == "refusing_port") {
        // Let the client observe the port error before the generic rejection.
        co_await allowAlternate_;
        co_await folly::coro::sleep(100ms);
        ++refusedConnects_;
        co_return makeError(RPCCode::kRequestRefused, "remote port temporarily refused");
      }
      co_return co_await service_.connect(ctx, req);
    }
    auto localNic = rdmaNicId(req.dev_name, req.port);
    bool crossedPorts = localNic != rdmaNicId(req.target_devname, req.target_port);
    bool blockedStandby = fault_ == Fault::PrefillPair && !crossedPorts && localNic != firstLocalNic_.load();
    if (blockedStandby && !delayedStandby_.exchange(true)) {
      // The first standby RPC expires before prefill begins. Fail the actual
      // handshake on this pair during prefill, so no cold-connect history exists.
      co_await folly::coro::sleep(1200ms);
      co_return makeError(RPCCode::kTimeout, "initial standby connect timed out");
    }
    if ((fault_ == Fault::CrossedPorts && crossedPorts) || blockedStandby) {
      // Keep a reachable LID/GID so client QP setup succeeds even across separate
      // fabrics. The nonexistent destination QP prevents handshake completion.
      IBConnectRsp response = req;
      response.dev = req.target_dev;
      response.dev_name = req.target_devname;
      response.port = req.target_port;
      response.qp_num ^= 1u << 23;
      ++unreachableConnects_;
      co_return response;
    }
    if (fault_ == Fault::PrefillPair && crossedPorts) {
      // Accept on the requester's rail for the alternate path to this logical
      // peer, including on hosts whose physical RoCE rails are isolated.
      auto onLocalRail = req;
      onLocalRail.target_dev = req.dev;
      onLocalRail.target_devname = req.dev_name;
      onLocalRail.target_port = req.port;
      auto response = co_await service_.connect(ctx, onLocalRail);
      if (response) {
        response->dev = req.target_dev;
        response->dev_name = req.target_devname;
        response->port = req.target_port;
      }
      co_return response;
    }
    uint64_t noNic = 0;
    firstLocalNic_.compare_exchange_strong(noNic, localNic);
    const auto isFirstPort = localNic == firstLocalNic_.load();
    if (!isFirstPort) {
      ++alternateAttempts_;
      if (fault_ == Fault::FirstLocalPort) co_await unreachablePortNegotiated_;
      onAlternate_();
      co_await allowAlternate_;
    }

    auto response = co_await service_.connect(ctx, req);
    if (isFirstPort && fault_ == Fault::FirstLocalPort && !injectedFirstFailure_.exchange(true)) {
      if (response) {
        // The peer really accepted this request. Give the client a different QP
        // number so its first SEND cannot complete, while the port stays ACTIVE.
        response->qp_num ^= 1u << 23;
        ++unreachableConnects_;
      }
      unreachablePortNegotiated_.post();
    }
    co_return response;
  }

  uint64_t firstLocalNic() const { return firstLocalNic_.load(); }
  unsigned alternateAttempts() const { return alternateAttempts_.load(); }
  unsigned unreachableConnects() const { return unreachableConnects_.load(); }
  unsigned queries() const { return queries_.load(); }
  unsigned stalePortErrors() const { return stalePortErrors_.load(); }
  unsigned refusedConnects() const { return refusedConnects_.load(); }
  void allowAlternate() { allowAlternate_.post(); }

 private:
  const IBQueryRsp peers_;
  const Fault fault_;
  const std::function<void()> onAlternate_;
  std::atomic<uint64_t> firstLocalNic_{0};
  std::atomic<unsigned> alternateAttempts_{0};
  std::atomic<unsigned> unreachableConnects_{0};
  std::atomic<unsigned> queries_{0};
  std::atomic<unsigned> stalePortErrors_{0};
  std::atomic<unsigned> refusedConnects_{0};
  std::atomic<bool> injectedFirstFailure_{false};
  std::atomic<bool> delayedStandby_{false};
  folly::coro::Baton unreachablePortNegotiated_;
  folly::coro::Baton allowAlternate_;
  IBConnectService service_;
};

class TestRDMALocalPortFailoverE2E : public TestRDMAPathFailoverE2E {
 protected:
  void SetUp() override {
    for (const auto &[linkLayer, ports] : activePortsByLinkLayer()) {
      if (ports.size() < 2) continue;
      peers_.devices.assign(ports.begin(), ports.begin() + 2);
      // Fix the slot offset so each candidate follows its own rail on both
      // single-fabric hosts and hosts with incompatible RoCE source GIDs.
      for (size_t base = 0; base < ports.size() * 2; ++base) {
        auto first = peers_.selectDevice("loopback test", base, 0);
        auto second = peers_.selectDevice("loopback test", base, 1);
        if (first && second && first->localNicId() == first->remoteNicId() &&
            second->localNicId() == second->remoteNicId() && first->localNicId() != second->localNicId()) {
          base_ = base;
          return;
        }
      }
    }
    GTEST_SKIP() << "needs compatible loopback routes on two active local RDMA ports";
  }

  void start(LocalPortFailoverService::Fault fault, uint64_t firstLocalNic = 0) {
    serverConfig_.groups(0).set_network_type(Address::TCP);
    server_ = std::make_unique<Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    auto &group = *server_->groups().front();

    clientConfig_.connection_probe().set_enabled(false);
    clientConfig_.io_worker().set_rdma_connect_timeout(1_s);
    client_ = std::make_unique<Client>(clientConfig_);
    auto &ioWorker = client_->ioWorker();
    auto key = AddressList(rdmaAddress().tcp());
    ioWorker.ibsocketRuntime().selectorBase.withLock([&](auto &map) { map[key] = base_; }, key);
    service_ = std::make_shared<LocalPortFailoverService>(
        serverConfig_.groups(0).io_worker().ibsocket(),
        group.ioWorker(),
        peers_,
        fault,
        [this] { expectNoPeerSuppression(); },
        firstLocalNic);
    ASSERT_OK(group.addSerdeService(std::shared_ptr(service_), Address::TCP));
    ASSERT_OK(group.addSerdeService(std::make_shared<EchoServiceImpl>(), Address::RDMA));
    ASSERT_OK(server_->start());
    ASSERT_OK(client_->start());
  }

  void advertiseAllZones() {
    auto &firstZones = peers_.devices[0].ports.front().zones;
    auto &secondZones = peers_.devices[1].ports.front().zones;
    std::set<std::string> zones(firstZones.begin(), firstZones.end());
    zones.insert(secondZones.begin(), secondZones.end());
    firstZones.assign(zones.begin(), zones.end());
    secondZones = firstZones;
  }

  void selectCrossedPaths() {
    advertiseAllZones();
    // Arrange the selector's initial round to use the two crossed pairs.
    auto matches = peers_.selectDevices("crossed test paths", base_, 0, 2);
    ASSERT_OK(matches);
    ASSERT_EQ(matches->size(), 2);
    if (matches->front().localNicId() == matches->front().remoteNicId()) {
      std::swap(peers_.devices[0], peers_.devices[1]);
      matches = peers_.selectDevices("crossed test paths", base_, 0, 2);
      ASSERT_OK(matches);
      ASSERT_EQ(matches->size(), 2);
    }
    ASSERT_EQ(matches->front().localNicId(), matches->back().remoteNicId());
    ASSERT_EQ(matches->back().localNicId(), matches->front().remoteNicId());
  }

  Address rdmaAddress() const {
    auto address = serverAddr();
    address.type = Address::RDMA;
    return address;
  }

  void expectNoPeerSuppression() {
    auto &worker = client_->ioWorker();
    for (const auto &peer : peers_.devices) {
      auto nic = rdmaNicId(peer.dev_name, peer.ports.front().port);
      EXPECT_FALSE(worker.ibsocketRuntime().isPathSuppressed(rdmaAddress(), nic, 60_s));
    }
    EXPECT_FALSE(worker.addressSuppressed(rdmaAddress()));
  }

  std::vector<TransportPtr> pooledRDMA() {
    auto &worker = client_->ioWorker();
    std::vector<TransportPtr> transports;
    for (const auto &ref : worker.snapshotOutcomeTransports()) {
      if (ref.addr == rdmaAddress()) {
        if (auto transport = worker.acquireOutcomeTransport(ref)) {
          transports.push_back(std::move(transport));
        }
      }
    }
    return transports;
  }

  IBQueryRsp peers_;
  uint64_t base_{0};
  std::shared_ptr<LocalPortFailoverService> service_;
};

TEST_F(TestRDMALocalPortFailoverE2E, ColdConnectSwitchesLocalPortBeforePublishing) {
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::FirstLocalPort));
  service_->allowAlternate();
  auto ctx = client_->serdeCtx(rdmaAddress());
  UserRequestOptions options;
  options.timeout = 2_s;
  options.sendRetryTimes = 0;
  EchoReq request;
  request.val = "cold local port failover";
  auto response = folly::coro::blockingWait(Echo<>::echo(ctx, request, &options));
  ASSERT_OK(response);
  EXPECT_EQ(response->val, request.val);

  auto transports = pooledRDMA();
  ASSERT_EQ(transports.size(), 1);
  EXPECT_TRUE(transports[0]->ibSocket()->ready());
  EXPECT_EQ(transports[0]->ibSocket()->remoteNicId(), transports[0]->ibSocket()->localNicId());
  EXPECT_NE(transports[0]->ibSocket()->localNicId(), service_->firstLocalNic());
  EXPECT_EQ(service_->alternateAttempts(), 1);
  EXPECT_EQ(service_->unreachableConnects(), 1);
  expectNoPeerSuppression();
}

TEST_F(TestRDMALocalPortFailoverE2E, PortErrorInvalidatesQueryDespiteLaterRefusal) {
  clientConfig_.io_worker().ibsocket().set_query_cache_ttl(30_s);
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::StaleDeviceQuery));
  SCOPE_EXIT { service_->allowAlternate(); };

  auto &worker = client_->ioWorker();
  auto result = folly::coro::blockingWait(worker.acquireTransport(rdmaAddress(), 3_s));
  EXPECT_EQ(service_->stalePortErrors(), 1);
  EXPECT_EQ(service_->refusedConnects(), 1);
  EXPECT_EQ(service_->queries(), 2);
  ASSERT_OK(result);
  EXPECT_TRUE((*result)->ibSocket()->ready());
}

TEST_F(TestRDMALocalPortFailoverE2E, PrefillPublishesSlowAlternateLocalPort) {
  clientConfig_.io_worker().transport_pool().set_max_connections(2);
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::None));
  SCOPE_EXIT { service_->allowAlternate(); };

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto &worker = client_->ioWorker();
    auto primary = co_await worker.acquireTransport(rdmaAddress(), 2_s);
    CO_ASSERT_OK(primary);
    auto deadline = RelativeTime::now() + 1_s;
    while (service_->alternateAttempts() == 0 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_EQ(service_->alternateAttempts(), 1);
    auto transports = pooledRDMA();
    CO_ASSERT_EQ(transports.size(), 1);
    CO_ASSERT_EQ(transports[0], *primary);

    auto echoOn = [](const TransportPtr &transport) -> CoTask<void> {
      serde::ClientContext ctx(transport);
      UserRequestOptions options;
      options.timeout = 1_s;
      options.sendRetryTimes = 0;
      EchoReq request;
      request.val = "local port standby";
      auto response = co_await Echo<>::echo(ctx, request, &options);
      CO_ASSERT_OK(response);
      CO_ASSERT_EQ(response->val, request.val);
    };
    co_await echoOn(*primary);

    service_->allowAlternate();
    deadline = RelativeTime::now() + 2_s;
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = pooledRDMA();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    CO_ASSERT_NE(transports[0]->ibSocket()->localNicId(), transports[1]->ibSocket()->localNicId());
    for (const auto &transport : transports) {
      CO_ASSERT_TRUE(transport->ibSocket()->ready());
      CO_ASSERT_EQ(transport->ibSocket()->remoteNicId(), transport->ibSocket()->localNicId());
      if (transport != *primary) co_await echoOn(transport);
    }
  }));
}

TEST_F(TestRDMALocalPortFailoverE2E, PrefillRestoresUncoveredRemoteNicAfterAlternateWins) {
  auto preferred = peers_.selectDevice("preferred test path", base_, 0);
  ASSERT_OK(preferred);
  clientConfig_.io_worker().transport_pool().set_max_connections(2);
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::FirstLocalPort, preferred->localNicId()));
  service_->allowAlternate();

  auto &worker = client_->ioWorker();
  auto winner = folly::coro::blockingWait(worker.acquireTransport(rdmaAddress(), 2_s));
  ASSERT_OK(winner);
  EXPECT_NE((*winner)->ibSocket()->remoteNicId(), preferred->remoteNicId());
  EXPECT_EQ(service_->unreachableConnects(), 1);

  auto deadline = RelativeTime::now() + 3_s;
  auto transports = pooledRDMA();
  while (transports.size() < 2 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(10ms);
    transports = pooledRDMA();
  }
  ASSERT_EQ(transports.size(), 2);
  for (const auto &transport : transports) {
    EXPECT_TRUE(transport->ibSocket()->ready());
    if (transport != *winner) {
      EXPECT_EQ(transport->ibSocket()->remoteNicId(), preferred->remoteNicId());
    }
  }
  EXPECT_NE(transports[0]->ibSocket()->remoteNicId(), transports[1]->ibSocket()->remoteNicId());
}

TEST_F(TestRDMALocalPortFailoverE2E, ExhaustedHandshakeRoundTriesUnattemptedPairs) {
  if (activeNicCount() != 2) {
    GTEST_SKIP() << "needs exactly two active RDMA ports to isolate four port pairs";
  }
  ASSERT_NO_FATAL_FAILURE(selectCrossedPaths());

  // Let the client's one-second handshake deadline win over the hardware retry.
  clientConfig_.io_worker().ibsocket().set_timeout(18);
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::CrossedPorts));
  service_->allowAlternate();

  auto &worker = client_->ioWorker();
  auto acquired = folly::coro::blockingWait(worker.acquireTransport(rdmaAddress(), 5_s));
  ASSERT_OK(acquired);
  ASSERT_TRUE((*acquired)->ibSocket()->ready());
  EXPECT_EQ((*acquired)->ibSocket()->remoteNicId(), (*acquired)->ibSocket()->localNicId());
  EXPECT_EQ(service_->unreachableConnects(), 2);
  expectNoPeerSuppression();
}

TEST_F(TestRDMALocalPortFailoverE2E, FailedHandshakePairsSurviveConnectLoopRetirement) {
  if (activeNicCount() != 2) {
    GTEST_SKIP() << "needs exactly two active RDMA ports to isolate four port pairs";
  }
  ASSERT_NO_FATAL_FAILURE(selectCrossedPaths());
  clientConfig_.io_worker().ibsocket().set_timeout(18);
  // Each connect loop has time for exactly one wave. The first acquire receives
  // the loop's terminal error and a subsequent acquire starts a fresh loop.
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(600_ms);
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::CrossedPorts));
  service_->allowAlternate();

  auto &worker = client_->ioWorker();
  auto first = folly::coro::blockingWait(worker.acquireTransport(rdmaAddress(), 2_s));
  ASSERT_ERROR(first, RPCCode::kConnectTimeout);
  ASSERT_EQ(service_->unreachableConnects(), 2);

  auto second = folly::coro::blockingWait(worker.acquireTransport(rdmaAddress(), 2_s));
  ASSERT_OK(second);
  EXPECT_TRUE((*second)->ibSocket()->ready());
  EXPECT_EQ((*second)->ibSocket()->remoteNicId(), (*second)->ibSocket()->localNicId());
  EXPECT_EQ(service_->unreachableConnects(), 2);
  expectNoPeerSuppression();
}

TEST_F(TestRDMALocalPortFailoverE2E, PrefillTriesDifferentPairAfterHandshakeTimeout) {
  if (activeNicCount() != 2) {
    GTEST_SKIP() << "needs exactly two active RDMA ports to isolate the standby path";
  }
  // Advertise both local zones on each logical peer without changing the first
  // wave's deterministic preference for the two straight pairs.
  advertiseAllZones();
  auto initial = peers_.selectDevices("prefill test paths", base_, 0, 2);
  ASSERT_OK(initial);
  ASSERT_EQ(initial->size(), 2);
  if (initial->front().localNicId() != initial->front().remoteNicId()) {
    std::swap(peers_.devices[0], peers_.devices[1]);
    initial = peers_.selectDevices("prefill test paths", base_, 0, 2);
    ASSERT_OK(initial);
    ASSERT_EQ(initial->size(), 2);
  }
  auto primaryNic = initial->front().localNicId();
  auto standbyNic = initial->back().localNicId();
  ASSERT_EQ(primaryNic, initial->front().remoteNicId());
  ASSERT_EQ(standbyNic, initial->back().remoteNicId());

  clientConfig_.io_worker().transport_pool().set_max_connections(2);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(4_s);
  clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(100_ms);
  clientConfig_.io_worker().ibsocket().set_timeout(18);
  ASSERT_NO_FATAL_FAILURE(start(LocalPortFailoverService::Fault::PrefillPair, primaryNic));

  auto &worker = client_->ioWorker();
  auto primary = folly::coro::blockingWait(worker.acquireTransport(rdmaAddress(), 2_s));
  ASSERT_OK(primary);
  ASSERT_EQ((*primary)->ibSocket()->remoteNicId(), primaryNic);

  auto deadline = RelativeTime::now() + 4_s;
  auto transports = pooledRDMA();
  while (transports.size() < 2 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(10ms);
    transports = pooledRDMA();
  }
  ASSERT_EQ(transports.size(), 2);
  for (const auto &transport : transports) {
    EXPECT_TRUE(transport->ibSocket()->ready());
    if (transport != *primary) {
      EXPECT_EQ(transport->ibSocket()->remoteNicId(), standbyNic);
      EXPECT_EQ(transport->ibSocket()->localNicId(), primaryNic);
    }
  }
  EXPECT_EQ(service_->unreachableConnects(), 1);
  expectNoPeerSuppression();
}

// Multiple negotiation listeners on the same server advertise the same RDMA NICs.
class TestRDMAAddressGroupPathsE2E : public TestRDMAPathFailoverE2E {
 protected:
  void SetUp() override {
    serverConfig_.set_groups_length(3);
    for (size_t i = 0; i < 3; ++i) {
      serverConfig_.groups(i).set_network_type(Address::RDMA);
    }
    clientConfig_.connection_probe().set_enabled(false);
    TestRDMAPathFailoverE2E::SetUp();
    for (const auto &group : server_->groups()) {
      addresses_.push(group->addressList().front());
    }
  }

  Address address(size_t index) const { return addresses_[index]; }

  std::vector<TransportPtr> rdmaTransports() {
    std::vector<TransportPtr> transports;
    auto &ioWorker = client_->ioWorker();
    for (const auto &ref : ioWorker.snapshotOutcomeTransports()) {
      if (auto transport = ioWorker.acquireOutcomeTransport(ref); transport && transport->isRDMA()) {
        transports.push_back(std::move(transport));
      }
    }
    return transports;
  }

  AddressList addresses_;
};

TEST_F(TestRDMAAddressGroupPathsE2E, PrefillsSlotsPerGroupAcrossNegotiationAddresses) {
  if (activeNicCount() < 2) {
    GTEST_SKIP() << "needs at least two active local RDMA NICs";
  }
  AddressList addrs{address(0), address(1)};
  AddressList reversed{address(1), address(0)};
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await ioWorker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);
    CO_ASSERT_EQ((*initial)->serverAddr(), address(0));
    CO_ASSERT_EQ((*initial)->endpoint(), addrs);

    auto deadline = RelativeTime::now() + Duration(5_s);
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      CO_ASSERT_EQ(transport->endpoint(), addrs);
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics.size(), 2);
    CO_ASSERT_TRUE(nics.contains(runtime.slotNic(addrs, 0)));
    CO_ASSERT_TRUE(nics.contains(runtime.slotNic(addrs, 1)));

    // Reversing insertion order must reuse both group slots, even if the
    // negotiation address of an existing connection was recently suppressed.
    ioWorker.markAddressFailure(address(0));
    for (size_t i = 0; i < 16; ++i) {
      auto result = co_await ioWorker.acquireTransport(i % 2 ? addrs : reversed, 1_s);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ((*result)->endpoint(), addrs);
      CO_ASSERT_TRUE(*result == transports[0] || *result == transports[1]);
    }
    CO_ASSERT_EQ(rdmaTransports().size(), 2);
  }));
}

TEST_F(TestRDMAAddressGroupPathsE2E, SuspectConnectionRemainsInItsGroup) {
  clientConfig_.io_worker().transport_pool().set_max_connections(1);
  AddressList addrs{address(0), address(1)};
  AddressList reversed{address(1), address(0)};
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await ioWorker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);
    auto nic = (*initial)->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic, 0);
    runtime.markPathFailure(addrs, nic);
    CO_ASSERT_TRUE(ioWorker.transportPathSuspect(**initial));

    // A second negotiation address does not create a second RDMA slot when the
    // group's only connection is valid but its remote path is suspect.
    auto begin = RelativeTime::now();
    auto result = co_await ioWorker.acquireTransport(reversed, 5_s);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(*result, *initial);
    CO_ASSERT_LT(RelativeTime::now() - begin, 1_s);
    CO_ASSERT_EQ(rdmaTransports().size(), 1);
  }));
}

TEST_F(TestRDMAAddressGroupPathsE2E, OverlappingGroupsHaveIndependentConnections) {
  clientConfig_.io_worker().transport_pool().set_max_connections(1);
  AddressList first{address(0), address(1)};
  AddressList second{address(0), address(2)};
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto firstTransport = co_await ioWorker.acquireTransport(first, 5_s);
    CO_ASSERT_OK(firstTransport);
    auto secondTransport = co_await ioWorker.acquireTransport(second, 5_s);
    CO_ASSERT_OK(secondTransport);
    CO_ASSERT_EQ((*firstTransport)->serverAddr(), address(0));
    CO_ASSERT_EQ((*secondTransport)->serverAddr(), address(0));
    CO_ASSERT_NE(*firstTransport, *secondTransport);
    CO_ASSERT_EQ((*firstTransport)->endpoint(), first);
    CO_ASSERT_EQ((*secondTransport)->endpoint(), second);

    auto reversedFirst = co_await ioWorker.acquireTransport(AddressList{address(1), address(0)}, 1_s);
    CO_ASSERT_OK(reversedFirst);
    CO_ASSERT_EQ(*reversedFirst, *firstTransport);
    auto reversedSecond = co_await ioWorker.acquireTransport(AddressList{address(2), address(0)}, 1_s);
    CO_ASSERT_OK(reversedSecond);
    CO_ASSERT_EQ(*reversedSecond, *secondTransport);
    CO_ASSERT_EQ(rdmaTransports().size(), 2);
  }));
}

struct PrefillFailureState {
  std::atomic<uint64_t> primaryNic{0};
  std::atomic<uint64_t> failedNic{0};
  std::atomic<size_t> queryAttempts{0};
  std::atomic<size_t> connectAttempts{0};
  std::atomic<size_t> coldStandbyTimeouts{0};
  std::atomic<size_t> missingNicQueries{0};
  std::atomic<size_t> permanentQueryFailures{0};
  std::atomic<size_t> standbyRefusals{0};
  std::atomic<uint32_t> standbyDelayMs{0};
  std::atomic<uint32_t> primaryQueryDelayMs{0};
  std::atomic<bool> recovered{false};
  std::atomic<bool> rejectPrimaryQuery{false};
  std::atomic<bool> rejectQueriesPermanently{false};
  std::atomic<bool> refuseStandbyConnect{false};
  std::atomic<bool> timeOutColdStandby{false};
};

class PrefillFailureService : public serde::ServiceWrapper<PrefillFailureService, IBConnect> {
 public:
  PrefillFailureService(const IBSocket::Config &config,
                        IOWorker &ioWorker,
                        std::shared_ptr<PrefillFailureState> state,
                        bool primary)
      : state_(std::move(state)),
        primary_(primary),
        service_(
            config,
            [&ioWorker](auto socket) { ASSERT_OK(ioWorker.addIBSocket(std::move(socket))); },
            [] { return 5_s; }) {}

  CoTryTask<IBQueryRsp> query(serde::CallContext &ctx, const IBQueryReq &req) {
    ++queries_;
    ++state_->queryAttempts;
    if (state_->primaryNic.load() != 0 && state_->rejectQueriesPermanently.load()) {
      ++state_->permanentQueryFailures;
      co_return makeError(RPCCode::kInvalidAddr, "negotiation address is permanently invalid");
    }
    if (primary_ && state_->primaryNic.load() != 0) {
      auto delay = state_->primaryQueryDelayMs.load();
      if (delay != 0) {
        co_await folly::coro::sleep(std::chrono::milliseconds(delay));
      }
    }
    if (primary_ && state_->rejectPrimaryQuery.load() && state_->primaryNic.load() != 0) {
      co_return makeError(RPCCode::kSocketClosed, "first negotiation listener unavailable");
    }
    auto result = co_await service_.query(ctx, req);
    CO_RETURN_ON_ERROR(result);
    const auto failedNic = state_->failedNic.load();
    if (failedNic != 0 && !state_->recovered.load()) {
      for (auto &dev : result->devices) {
        std::erase_if(dev.ports, [&](const auto &port) { return rdmaNicId(dev.dev_name, port.port) == failedNic; });
      }
      ++state_->missingNicQueries;
    }
    co_return result;
  }

  CoTryTask<IBConnectRsp> connect(serde::CallContext &ctx, const IBConnectReq &req) {
    ++state_->connectAttempts;
    const auto nic = rdmaNicId(req.target_devname, req.target_port);
    uint64_t primaryNic = 0;
    // Claim the first request at admission. Otherwise concurrent negotiations
    // can both accept before either observes the other's primary NIC.
    if (state_->primaryNic.compare_exchange_strong(primaryNic, nic)) {
      primaryNic = nic;
    }
    if (nic != primaryNic && state_->timeOutColdStandby.load() && state_->queryAttempts.load() == 1) {
      // Keep the standby slot empty after the shared cold query. These tests
      // disable query caching so a retry has to use a fresh negotiation RPC.
      ++state_->coldStandbyTimeouts;
      co_return makeError(RPCCode::kTimeout, "standby connection timed out on the first query");
    }
    if (nic != primaryNic && state_->refuseStandbyConnect.load()) {
      ++state_->standbyRefusals;
      co_return makeError(RPCCode::kRequestRefused, "standby connection temporarily refused");
    }
    if (nic != primaryNic && !state_->recovered.load()) {
      state_->failedNic.store(nic);
      co_return makeError(RPCCode::kIBOpenPortFailed, "standby NIC is temporarily unavailable");
    }
    if (nic != primaryNic) {
      auto delay = state_->standbyDelayMs.load();
      if (delay != 0) {
        co_await folly::coro::sleep(std::chrono::milliseconds(delay));
      }
    }
    co_return co_await service_.connect(ctx, req);
  }

  size_t queries() const { return queries_.load(); }

 private:
  const std::shared_ptr<PrefillFailureState> state_;
  const bool primary_;
  std::atomic<size_t> queries_{0};
  IBConnectService service_;
};

class TestRDMAAddressGroupPrefillE2E : public TestRDMAPathFailoverE2E {
 protected:
  void SetUp() override {
    if (activeNicCount() < 2) {
      GTEST_SKIP() << "needs at least two active local RDMA NICs";
    }
    serverConfig_.set_groups_length(2);
    for (size_t i = 0; i < 2; ++i) {
      serverConfig_.groups(i).set_network_type(Address::TCP);
    }
    server_ = std::make_unique<Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    // Service 0 must be the first canonical negotiation address, regardless of
    // which ephemeral port each server group received.
    std::sort(groupIndices_.begin(), groupIndices_.end(), [&](size_t lhs, size_t rhs) {
      return uint64_t(server_->groups()[lhs]->addressList().front()) <
             uint64_t(server_->groups()[rhs]->addressList().front());
    });
    for (size_t i = 0; i < 2; ++i) {
      auto groupIndex = groupIndices_[i];
      auto &group = *server_->groups()[groupIndex];
      services_[i] = std::make_shared<PrefillFailureService>(serverConfig_.groups(groupIndex).io_worker().ibsocket(),
                                                             group.ioWorker(),
                                                             state_,
                                                             i == 0);
      ASSERT_OK(group.addSerdeService(std::shared_ptr(services_[i]), Address::TCP));
    }
    ASSERT_OK(server_->start());
    clientConfig_.connection_probe().set_enabled(false);
    clientConfig_.io_worker().transport_pool().set_max_connections(2);
    clientConfig_.io_worker().ibsocket().set_query_cache_ttl(100_ms);
    clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(5_s);
    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
  }

  Address address(size_t index) const {
    auto addr = server_->groups()[groupIndices_[index]]->addressList().front();
    addr.type = Address::RDMA;
    return addr;
  }

  std::vector<TransportPtr> rdmaTransports() {
    std::vector<TransportPtr> transports;
    auto &worker = client_->ioWorker();
    for (const auto &ref : worker.snapshotOutcomeTransports()) {
      if (auto transport = worker.acquireOutcomeTransport(ref); transport && transport->isRDMA()) {
        transports.push_back(std::move(transport));
      }
    }
    return transports;
  }

  const std::shared_ptr<PrefillFailureState> state_ = std::make_shared<PrefillFailureState>();
  std::array<size_t, 2> groupIndices_{0, 1};
  std::array<std::shared_ptr<PrefillFailureService>, 2> services_;
};

TEST_F(TestRDMAAddressGroupPrefillE2E, FailedStandbyNicIsProbedBeforeRetryingAnotherAlias) {
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await worker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);

    auto deadline = RelativeTime::now() + 5_s;
    while (state_->missingNicQueries.load() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_GE(state_->missingNicQueries.load(), 2);
    const auto failedNic = state_->failedNic.load();
    CO_ASSERT_NE(failedNic, 0);
    CO_ASSERT_NE(failedNic, state_->primaryNic.load());
    // The rejected standby attempt must enter query-only probing. Trying the
    // other TCP alias immediately would fill slot 1 on another NIC and end prefill.
    CO_ASSERT_EQ(state_->connectAttempts.load(), 2);
    CO_ASSERT_EQ(rdmaTransports().size(), 1);
    CO_ASSERT_EQ(worker.ibsocketRuntime().slotNic(addrs, 1), failedNic);

    state_->recovered.store(true);
    deadline = RelativeTime::now() + 5_s;
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      CO_ASSERT_EQ(transport->endpoint(), addrs);
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics, (std::set<uint64_t>{state_->primaryNic.load(), failedNic}));
    CO_ASSERT_EQ(state_->connectAttempts.load(), 3);
  }));
}

TEST_F(TestRDMAAddressGroupPrefillE2E, QueryFailureCanFailOverBeforeNicSetup) {
  state_->recovered.store(true);
  state_->rejectPrimaryQuery.store(true);
  state_->timeOutColdStandby.store(true);
  // Force each new RDMA connection to query its selected negotiation address.
  clientConfig_.io_worker().ibsocket().set_query_cache_ttl(Duration::zero());
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await worker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);
    auto deadline = RelativeTime::now() + 5_s;
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    CO_ASSERT_EQ(services_[0]->queries(), 2);
    CO_ASSERT_EQ(services_[1]->queries(), 1);
    CO_ASSERT_EQ(state_->connectAttempts.load(), 2 + state_->coldStandbyTimeouts.load());
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics.size(), 2);
  }));
}

TEST_F(TestRDMAAddressGroupPrefillE2E, TCPRetryExhaustionRemainsEligibleAfterPrefillBackoff) {
  state_->recovered.store(true);
  state_->refuseStandbyConnect.store(true);
  clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(300_ms);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(8_s);
  auto &worker = client_->ioWorker();

  // Separate listeners let negotiation disappear while the server and its
  // already-established primary RDMA connection remain alive.
  std::array<Listener::Config, 2> listenerConfigs;
  std::array<std::unique_ptr<Listener>, 2> listeners;
  auto startListeners = [&] {
    for (size_t i = 0; i < listeners.size(); ++i) {
      auto groupIndex = groupIndices_[i];
      auto &group = *server_->groups()[groupIndex];
      listeners[i] = std::make_unique<Listener>(listenerConfigs[i],
                                                serverConfig_.groups(groupIndex).io_worker().ibsocket(),
                                                group.ioWorker(),
                                                server_->tpg().connThreadPool(),
                                                Address::TCP);
      ASSERT_OK(listeners[i]->setup());
      ASSERT_OK(listeners[i]->start(group));
      // The replacement listener must expose the same negotiation endpoint.
      listenerConfigs[i].set_listen_port(listeners[i]->addressList().front().port);
    }
  };
  ASSERT_NO_FATAL_FAILURE(startListeners());
  AddressList addrs;
  for (const auto &listener : listeners) {
    auto addr = listener->addressList().front();
    addr.type = Address::RDMA;
    addrs.push(addr);
  }
  ASSERT_EQ(addrs.size(), 2);
  auto initial = folly::coro::blockingWait(worker.acquireTransport(addrs, 5_s));
  ASSERT_OK(initial);
  auto deadline = RelativeTime::now() + 2_s;
  while (state_->standbyRefusals.load() == 0 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_EQ(state_->standbyRefusals.load(), 1);
  ASSERT_EQ(state_->connectAttempts.load(), 2);

  // The rejected standby is now backing off. Remove only TCP negotiation
  // transports so its next round must perform real, refused TCP connects.
  for (auto &listener : listeners) {
    listener.reset();
  }
  for (auto addr : addrs) {
    worker.dropConnections(AddressList(addr.tcp()));
  }
  state_->refuseStandbyConnect.store(false);
  for (auto addr : addrs) {
    deadline = RelativeTime::now() + 3_s;
    while (!worker.addressSuppressed(addr.tcp()) && RelativeTime::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(worker.addressSuppressed(addr.tcp()));
    // Observe the TCP retry limit directly. This is not an RDMA acquire and
    // cannot restart prefill after an exhausted candidate was removed.
    auto refused = folly::coro::blockingWait(worker.acquireTransport(addr.tcp(), 2_s));
    ASSERT_ERROR(refused, RPCCode::kConnectFailed);
    EXPECT_NE(refused.error().message().find("Socket not open"), std::string_view::npos);
  }
  ASSERT_FALSE((*initial)->invalidated());
  ASSERT_EQ(rdmaTransports().size(), 1);

  ASSERT_NO_FATAL_FAILURE(startListeners());
  deadline = RelativeTime::now() + 5_s;
  auto transports = rdmaTransports();
  while (transports.size() < 2 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(10ms);
    transports = rdmaTransports();
  }
  ASSERT_EQ(transports.size(), 2);
  EXPECT_NE(std::find(transports.begin(), transports.end(), *initial), transports.end());
  std::set<uint64_t> nics;
  for (const auto &transport : transports) {
    EXPECT_EQ(transport->endpoint(), addrs);
    nics.insert(transport->ibSocket()->remoteNicId());
  }
  EXPECT_EQ(nics.size(), 2);
  EXPECT_EQ(state_->connectAttempts.load(), 3);
}

TEST_F(TestRDMAAddressGroupPrefillE2E, PermanentQueryErrorsRemainExcludedAfterBackoff) {
  state_->recovered.store(true);
  state_->rejectQueriesPermanently.store(true);
  state_->timeOutColdStandby.store(true);
  clientConfig_.io_worker().ibsocket().set_query_cache_ttl(Duration::zero());
  clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(100_ms);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(2_s);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  auto initial = folly::coro::blockingWait(worker.acquireTransport(addrs, 5_s));
  ASSERT_OK(initial);
  auto deadline = RelativeTime::now() + 1_s;
  while (state_->permanentQueryFailures.load() < 2 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_EQ(state_->permanentQueryFailures.load(), 2);
  ASSERT_EQ(services_[0]->queries(), 2);
  ASSERT_EQ(services_[1]->queries(), 1);
  // Only transient TCP retry exhaustion regains eligibility. Resetting every
  // candidate after backoff would retry these permanent errors and fill slot 1.
  state_->rejectQueriesPermanently.store(false);
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(services_[0]->queries(), 2);
  EXPECT_EQ(services_[1]->queries(), 1);
  EXPECT_EQ(state_->connectAttempts.load(), 1 + state_->coldStandbyTimeouts.load());
  EXPECT_EQ(rdmaTransports().size(), 1);
  EXPECT_FALSE((*initial)->invalidated());
}

TEST_F(TestRDMAAddressGroupPrefillE2E, SlowStandbyGetsFullConnectionTimeout) {
  state_->recovered.store(true);
  state_->standbyDelayMs.store(600);
  clientConfig_.io_worker().set_rdma_connect_timeout(1_s);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(2_s);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await worker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);

    // The primary connection is fast; only the standby handshake takes 600ms.
    // Its normal 1s timeout must not be divided into 500ms per TCP alias on
    // every prefill attempt, which would leave this healthy slot empty forever.
    auto deadline = RelativeTime::now() + 3_s;
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    CO_ASSERT_EQ(state_->connectAttempts.load(), 2);
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      CO_ASSERT_EQ(transport->endpoint(), addrs);
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics.size(), 2);
    CO_ASSERT_TRUE(nics.contains((*initial)->ibSocket()->remoteNicId()));
  }));
}

TEST_F(TestRDMAAddressGroupPrefillE2E, TimedOutQueryLeavesBudgetForStandbyAlias) {
  state_->recovered.store(true);
  state_->primaryQueryDelayMs.store(600);
  state_->timeOutColdStandby.store(true);
  clientConfig_.io_worker().set_rdma_connect_timeout(200_ms);
  clientConfig_.io_worker().transport_pool().set_connect_retry_max_time(2_s);
  clientConfig_.io_worker().ibsocket().set_query_cache_ttl(Duration::zero());
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await worker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);

    // A succeeds for the initial connection, then every later query consumes
    // its full 200ms allowance. B must receive its own allowance before prefill
    // backs off; resetting to A after a full-round timeout would leave slot 1 empty.
    auto deadline = RelativeTime::now() + 2_s;
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    CO_ASSERT_EQ(services_[0]->queries(), 2);
    CO_ASSERT_EQ(services_[1]->queries(), 1);
    CO_ASSERT_EQ(state_->connectAttempts.load(), 2 + state_->coldStandbyTimeouts.load());
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      CO_ASSERT_EQ(transport->endpoint(), addrs);
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics.size(), 2);
  }));
}

TEST_F(TestRDMAAddressGroupPrefillE2E, ProbeQueryFailureSwitchesAliasesAndRestoresStandbyNic) {
  state_->rejectPrimaryQuery.store(true);
  clientConfig_.io_worker().ibsocket().set_query_cache_ttl(Duration::zero());
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await worker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);
    auto deadline = RelativeTime::now() + 3_s;
    while (state_->missingNicQueries.load() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
    }
    // A's TCP connection remains healthy, but its query RPC always fails. The
    // probe must reach B, whose successful replies report that the NIC is down.
    CO_ASSERT_GE(state_->missingNicQueries.load(), 2);
    CO_ASSERT_GE(services_[0]->queries(), 2);  // Initial query and at least one failed probe.
    CO_ASSERT_GE(services_[1]->queries(), 2);  // Successful probes reporting the NIC is absent.
    CO_ASSERT_EQ(state_->connectAttempts.load(), 2);
    CO_ASSERT_EQ(rdmaTransports().size(), 1);
    const auto failedNic = state_->failedNic.load();
    CO_ASSERT_NE(failedNic, 0);

    state_->recovered.store(true);
    deadline = RelativeTime::now() + 3_s;
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics, (std::set<uint64_t>{state_->primaryNic.load(), failedNic}));
    CO_ASSERT_EQ(state_->connectAttempts.load(), 3);
  }));
}

TEST_F(TestRDMAAddressGroupPrefillE2E, BackgroundRepairGetsFullPerAddressTimeout) {
  state_->recovered.store(true);
  state_->standbyDelayMs.store(600);
  clientConfig_.io_worker().set_rdma_connect_timeout(1_s);
  clientConfig_.io_worker().transport_pool().set_prefill_connections(false);
  const AddressList addrs{address(0), address(1)};
  auto &worker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await worker.acquireTransport(addrs, 5_s);
    CO_ASSERT_OK(initial);
    worker.ibsocketRuntime().markPathFailure(addrs, (*initial)->ibSocket()->remoteNicId());
    // Returning the suspect connection starts a waiter-free repair into the
    // empty slot. Do not issue more acquires: this one repair must finish.
    auto fallback = co_await worker.acquireTransport(addrs, 1_s);
    CO_ASSERT_OK(fallback);
    CO_ASSERT_EQ(*fallback, *initial);

    auto deadline = RelativeTime::now() + 3_s;
    auto transports = rdmaTransports();
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
      transports = rdmaTransports();
    }
    CO_ASSERT_EQ(transports.size(), 2);
    CO_ASSERT_EQ(state_->connectAttempts.load(), 2);
    std::set<uint64_t> nics;
    for (const auto &transport : transports) {
      CO_ASSERT_EQ(transport->endpoint(), addrs);
      nics.insert(transport->ibSocket()->remoteNicId());
    }
    CO_ASSERT_EQ(nics.size(), 2);
  }));
}

TEST_F(TestRDMAPathFailoverE2E, PathVerdictCacheObservesCooldownHotUpdate) {
  clientConfig_.io_worker().transport_pool().set_max_connections(1);
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);
    auto transport = *result;
    auto nic = transport->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic, 0);

    runtime.markPathFailure(addr, nic);
    clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(Duration::zero());
    CO_ASSERT_FALSE(ioWorker.transportPathSuspect(*transport));

    clientConfig_.io_worker().ibsocket().set_path_failover_cooldown(60_s);
    CO_ASSERT_TRUE(ioWorker.transportPathSuspect(*transport));
  }));
}

TEST_F(TestRDMAPathFailoverE2E, FreshQueryProbesRemoteNicState) {
  clientConfig_.io_worker().transport_pool().set_max_connections(1);
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);
    auto nic = (*result)->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic, 0);
    CO_ASSERT_EQ(runtime.slotNic(addr, 0), nic);

    static const folly::atomic_shared_ptr<const CoreRequestOptions> options{std::make_shared<CoreRequestOptions>()};
    auto tcpAddr = Address(addr.ip, addr.port, Address::TCP);
    auto ctx = serde::ClientContext(ioWorker, tcpAddr, options);

    auto active = co_await IBSocket::probeRemoteNic(ctx, 5_s, runtime, nic);
    CO_ASSERT_OK(active);
    CO_ASSERT_TRUE(*active);

    auto missing = co_await IBSocket::probeRemoteNic(ctx, 5_s, runtime, rdmaNicId("missing_nic", 1));
    CO_ASSERT_OK(missing);
    CO_ASSERT_FALSE(*missing);
  }));
}

TEST_F(TestRDMAPathFailoverE2E, AcquireFallsBackToSuspectImmediately) {
  // With max_connections == 1 the only pooled transport is on the suppressed path
  // and there is no free slot for a healthy-path replacement: acquire must return
  // the suspect (but valid) transport right away instead of blocking on a reconnect.
  clientConfig_.io_worker().transport_pool().set_max_connections(1);
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result0 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result0);
    auto t0 = *result0;
    auto nic0 = t0->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic0, 0);

    runtime.markPathFailure(addr, nic0);
    for (int i = 0; i < 4; ++i) {
      auto begin = RelativeTime::now();
      auto result = co_await ioWorker.acquireTransport(addr, 5_s);
      auto elapsed = RelativeTime::now() - begin;
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->get(), t0.get());
      CO_ASSERT_LT(elapsed.asMs().count(), 1000);
    }
    CO_ASSERT_FALSE(t0->invalidated());
  }));
}

TEST_F(TestRDMAPathFailoverE2E, SuspectFallbackRepairsPathInBackground) {
  if (activeNicCount() < 2) {
    GTEST_SKIP() << "needs at least two active local RDMA NICs";
  }
  // Prefill disabled: after the first connect, slot 1 stays empty. When the only
  // pooled transport becomes path-suspect, acquire returns it immediately and a
  // background connect builds a healthy-path connection on the free slot.
  clientConfig_.io_worker().transport_pool().set_prefill_connections(false);
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result0 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result0);
    auto t0 = *result0;
    auto nic0 = t0->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic0, 0);

    // The suspect transport is returned immediately (not a newly built one)...
    runtime.markPathFailure(addr, nic0);
    auto result1 = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result1);
    CO_ASSERT_EQ(result1->get(), t0.get());

    // ...and the background repair eventually pools a connection on another NIC.
    auto deadline = RelativeTime::now() + Duration(5_s);
    uint64_t otherNic = 0;
    while (otherNic == 0 && RelativeTime::now() < deadline) {
      auto next = co_await ioWorker.acquireTransport(addr, 1_s);
      CO_ASSERT_OK(next);
      if (auto nic = (*next)->ibSocket()->remoteNicId(); nic != nic0) {
        otherNic = nic;
      }
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_NE(otherNic, 0);
    CO_ASSERT_FALSE(t0->invalidated());
  }));
}

TEST_F(TestRDMAPathFailoverE2E, AdministrativeCloseDoesNotMarkPath) {
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  auto &runtime = ioWorker.ibsocketRuntime();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);
    auto t0 = *result;
    auto nic0 = t0->ibSocket()->remoteNicId();
    CO_ASSERT_NE(nic0, 0);

    // An administrative close must not mark the path as failed.
    t0->invalidate(/*logError=*/false);
    std::this_thread::sleep_for(200ms);
    CO_ASSERT_FALSE(runtime.isPathSuppressed(addr, nic0, 60_s));
  }));
}

class TestRDMAConnectionProbeE2E : public TestRDMAPathFailoverE2E {
 public:
  static void SetUpTestSuite() {
    int count = 0;
    auto devices = ibv_get_device_list(&count);
    if (devices) {
      ibv_free_device_list(devices);
    }
    if (count == 0) {
      GTEST_SKIP() << "needs a local RDMA device";
    }
    SetupIB::SetUpTestSuite();
  }

 protected:
  void SetUp() override {
    if (activeNicCount() == 0) {
      GTEST_SKIP() << "needs an active local RDMA port";
    }
    serverConfig_.set_groups_length(2);
    serverConfig_.groups(1).set_network_type(Address::TCP);
    // Tests enable probes after establishing their idle connections.
    clientConfig_.connection_probe().set_enabled(false);
    TestRDMAPathFailoverE2E::SetUp();
    auto &probe = clientConfig_.connection_probe();
    probe.set_interval(25_ms);
    probe.set_timeout(100_ms);
    probe.set_failure_threshold(2);
  }
};

TEST_F(TestRDMAConnectionProbeE2E, ProbesEveryIdleStandbyConnection) {
  if (activeNicCount() < 2) {
    GTEST_SKIP() << "needs at least two active local RDMA NICs";
  }
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(initial);

    std::vector<TransportPtr> transports;
    auto deadline = RelativeTime::now() + Duration(5_s);
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      transports.clear();
      for (const auto &ref : ioWorker.snapshotOutcomeTransports()) {
        if (ref.addr == addr) {
          if (auto transport = ioWorker.acquireOutcomeTransport(ref)) {
            transports.push_back(std::move(transport));
          }
        }
      }
      if (transports.size() < 2) {
        co_await folly::coro::sleep(10ms);
      }
    }
    CO_ASSERT_EQ(transports.size(), 2);
    CO_ASSERT_NE(transports[0]->ibSocket()->remoteNicId(), transports[1]->ibSocket()->remoteNicId());
    for (const auto &transport : transports) {
      // RDMA negotiation uses TCP; neither ready QP has carried an RPC yet.
      CO_ASSERT_FALSE(transport->hasSentMessage());
    }

    std::vector<TransportPtr> tcpTransports;
    for (const auto &ref : ioWorker.snapshotOutcomeTransports()) {
      if (ref.addr == addr.tcp()) {
        if (auto transport = ioWorker.acquireOutcomeTransport(ref)) {
          tcpTransports.push_back(std::move(transport));
        }
      }
    }
    CO_ASSERT_FALSE(tcpTransports.empty());
    auto tcp = co_await ioWorker.acquireTransport(server_->groups()[1]->addressList().front(), 2_s);
    CO_ASSERT_OK(tcp);
    CO_ASSERT_FALSE((*tcp)->hasSentMessage());
    tcpTransports.push_back(*tcp);

    clientConfig_.connection_probe().set_enabled(true);
    deadline = RelativeTime::now() + Duration(2_s);
    while ((!transports[0]->hasSentMessage() || !transports[1]->hasSentMessage()) && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
    }
    for (const auto &transport : transports) {
      CO_ASSERT_TRUE(transport->hasSentMessage());
    }

    // Leave both connections idle for longer than two failed probes would take.
    // Their survival also checks that RDMA echo responses complete round trips.
    co_await folly::coro::sleep(500ms);
    CO_ASSERT_FALSE((*tcp)->hasSentMessage());
    for (const auto &transport : tcpTransports) {
      // Neither ordinary TCP nor the TCP connections used for RDMA negotiation
      // receive echo responses that would refresh their activity timestamps.
      CO_ASSERT_FALSE(transport->invalidated());
      CO_ASSERT_TRUE(transport->expired(250_ms));
    }
    // Explicit application RPCs must still work over the excluded TCP transport.
    transports.push_back(*tcp);
    for (const auto &transport : transports) {
      CO_ASSERT_FALSE(transport->invalidated());
      serde::ClientContext ctx(transport);
      UserRequestOptions options;
      options.timeout = 1_s;
      options.sendRetryTimes = 0;
      serde::echo::Message request;
      request.str = "standby";
      auto response = co_await serde::echo::Service<>::echo(ctx, request, &options);
      CO_ASSERT_OK(response);
      CO_ASSERT_EQ(response->str, request.str);
    }
  }));
}

TEST_F(TestRDMAConnectionProbeE2E, FrozenPeerIsInvalidatedAndBusinessRecovers) {
  clientConfig_.io_worker().transport_pool().set_max_connections(1);
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();
  SCOPE_EXIT { server_->setFrozen(false); };

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto initial = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(initial);
    auto transport = *initial;
    CO_ASSERT_FALSE(transport->hasSentMessage());
    ConnectionManager::OutcomeTransportRef original{addr, transport};
    auto tcp = co_await ioWorker.acquireTransport(server_->groups()[1]->addressList().front(), 2_s);
    CO_ASSERT_OK(tcp);
    CO_ASSERT_FALSE((*tcp)->hasSentMessage());

    // Drop both RDMA and ordinary TCP application requests. The separate TCP
    // negotiation endpoint remains available; no business RPC drives detection.
    server_->setFrozen(true);
    clientConfig_.connection_probe().set_enabled(true);
    auto deadline = RelativeTime::now() + Duration(2_s);
    while (!transport->invalidated() && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
    }
    CO_ASSERT_TRUE(transport->hasSentMessage());
    CO_ASSERT_TRUE(transport->invalidated());
    CO_ASSERT_EQ(ioWorker.acquireOutcomeTransport(original), nullptr);
    CO_ASSERT_FALSE((*tcp)->hasSentMessage());
    CO_ASSERT_FALSE((*tcp)->invalidated());

    clientConfig_.connection_probe().set_enabled(false);
    server_->setFrozen(false);
    auto ctx = client_->serdeCtx(addr);
    EchoReq request;
    request.val = "recovered";
    auto response = co_await Echo<>::echo(ctx, request);
    CO_ASSERT_OK(response);
    CO_ASSERT_EQ(response->val, request.val);
    auto recovered = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(recovered);
    CO_ASSERT_NE(recovered->get(), transport.get());
    CO_ASSERT_FALSE((*recovered)->invalidated());

    serde::ClientContext tcpCtx(*tcp);
    serde::echo::Message tcpRequest;
    tcpRequest.str = "tcp still usable";
    auto tcpResponse = co_await serde::echo::Service<>::echo(tcpCtx, tcpRequest);
    CO_ASSERT_OK(tcpResponse);
    CO_ASSERT_EQ(tcpResponse->str, tcpRequest.str);
  }));
}

TEST_F(TestRDMAConnectionProbeE2E, BoundedConcurrencyAndStopDoNotProbeQueuedSlot) {
  auto &ioWorker = client_->ioWorker();
  clientConfig_.connection_probe().set_max_concurrency(1);
  clientConfig_.connection_probe().set_timeout(300_ms);
  SCOPE_EXIT { server_->setFrozen(false); };

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto acquired = co_await ioWorker.acquireTransport(serverAddr(), 5_s);
    CO_ASSERT_OK(acquired);
    std::vector<TransportPtr> transports;
    auto deadline = RelativeTime::now() + Duration(5_s);
    while (transports.size() < 2 && RelativeTime::now() < deadline) {
      transports.clear();
      for (const auto &ref : ioWorker.snapshotOutcomeTransports()) {
        if (ref.addr == serverAddr()) {
          if (auto transport = ioWorker.acquireOutcomeTransport(ref)) {
            transports.push_back(std::move(transport));
          }
        }
      }
      if (transports.size() < 2) {
        co_await folly::coro::sleep(10ms);
      }
    }
    CO_ASSERT_EQ(transports.size(), 2);
    auto sentCount = [&] { return transports[0]->hasSentMessage() + transports[1]->hasSentMessage(); };
    CO_ASSERT_EQ(sentCount(), 0);
    server_->setFrozen(true);
    clientConfig_.connection_probe().set_enabled(true);
    deadline = RelativeTime::now() + Duration(2_s);
    while (sentCount() == 0 && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(10ms);
    }
    co_await folly::coro::sleep(50ms);
    CO_ASSERT_EQ(sentCount(), 1);
    auto start = RelativeTime::now();
    client_->stopAndJoin();
    CO_ASSERT_LT(RelativeTime::now() - start, 1_s);
    CO_ASSERT_EQ(sentCount(), 1);
  }));
}

}  // namespace
}  // namespace hf3fs::net::test
