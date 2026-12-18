#include "common/net/Client.h"
#include "common/net/NodeSharedRDMABandwidth.h"
#include "common/net/RDMAControl.h"
#include "common/net/RequestOptions.h"
#include "common/net/Server.h"
#include "common/serde/ClientContext.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

struct RDMAControlService : serde::ServiceWrapper<RDMAControlService, RDMAControl> {
  CoTryTask<RDMATransmissionRsp> apply(serde::CallContext &ctx, const RDMATransmissionReq &req) {
    auto &tr = ctx.transport();
    if (!tr->isRDMA()) {
      co_return makeError(StatusCode::kInvalidArg);
    }
    serde::ClientContext clientCtx(tr);
    auto result = co_await RDMAControl<>::apply(clientCtx, req);
    co_return result;
  }
};

TEST(TestRDMAControl, Normal) {
  SetupIB::SetUpTestSuite();

  net::Server::Config serverConfig;
  net::Server server_{serverConfig};
  ASSERT_OK(server_.setup());
  ASSERT_OK(server_.start());
  ASSERT_OK(server_.addSerdeService(std::make_unique<RDMAControlService>()));

  net::Client::Config clientConfig;
  ASSERT_EQ(clientConfig.rdma_control().node_shared_directory(), Path{"/dev/shm"});
  net::Client client_{clientConfig};
  ASSERT_OK(client_.start());
  auto ctx = client_.serdeCtx(server_.groups().front()->addressList().front());

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    {
      RDMATransmissionReq req;
      auto result = co_await RDMAControl<>::apply(ctx, req);
      if (result.hasError()) {
        std::cout << result.error().describe() << std::endl;
      }
      CO_ASSERT_OK(result);
    }
  }));
}

TEST(TestRDMAControl, BoundedAdmission) {
  RDMAControlConfig config;
  config.set_max_concurrent_transmission(0);
  auto limiter = std::make_shared<RDMATransmissionLimiter>(config);
  auto admitted = folly::coro::blockingWait(limiter->acquire(UINT8_MAX, 0, 1, 10_ms));
  ASSERT_FALSE(admitted);
}

TEST(TestRDMAControl, ReadGuardReleasesAdmission) {
  RDMAControlImpl::Config config;
  config.set_max_concurrent_transmission(1);
  RDMAControlImpl control(config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = co_await control.acquireRead(UINT8_MAX, 0, 1, 1_s);
    CO_ASSERT_TRUE(first);
    auto blocked = co_await control.acquireRead(UINT8_MAX, 0, 1, 10_ms);
    CO_ASSERT_FALSE(blocked);

    *first = {};
    auto second = co_await control.acquireRead(UINT8_MAX, 0, 1, 1_s);
    CO_ASSERT_TRUE(second);
  }());
}

struct LegacyRequest {
  SERDE_STRUCT_FIELD(uuid, size_t{});
};

TEST(TestRDMAControl, LegacyApplyWithoutByteCountOrDeadline) {
  RDMATransmissionReq decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(LegacyRequest{41})));
  ASSERT_EQ(decoded.uuid, 41u);
  ASSERT_EQ(decoded.bytes, 0u);

  folly::test::TemporaryDirectory directory;
  RDMAControlConfig config;
  config.set_enable_node_shared(true);
  config.set_node_shared_directory(Path(directory.path().string()));
  config.set_max_concurrent_transmission(1);
  auto limiter = std::make_shared<RDMATransmissionLimiter>(config);
  ASSERT_OK(limiter->start());
  // The old wire format cannot identify any bandwidth cost. With an occupied slot
  // it must still wait until a release or until the original request disappears.
  auto first = folly::coro::blockingWait(limiter->acquire(UINT8_MAX, 0, decoded.bytes, std::nullopt));
  ASSERT_OK(first);
  size_t checks = 0;
  auto stale = folly::coro::blockingWait(
      limiter->acquire(UINT8_MAX, 0, decoded.bytes, std::nullopt, [&] { return ++checks < 3; }));
  ASSERT_ERROR(stale, RPCCode::kRequestExpired);
  ASSERT_EQ(checks, 3);
  first->release();
  ASSERT_OK(folly::coro::blockingWait(limiter->acquire(UINT8_MAX, 0, 0, 1_s)));
}

TEST(TestRDMAControl, NodeSharedClientsUseCallerThresholdAndOneBandwidthPolicy) {
  SetupIB::SetUpTestSuite();
  const auto &device = IBDevice::all().front();
  const auto port = device->ports().begin()->first;
  ASSERT_GT(device->linkSpeedGbps(port), 0);
  folly::test::TemporaryDirectory directory;
  RDMAControlConfig lowConfig;
  ASSERT_FALSE(lowConfig.set_node_shared_directory(Path("relative")));
  ASSERT_OK(lowConfig.update(toml::table{{"enable_node_shared", true},
                                         {"node_shared_directory", directory.path().string()},
                                         {"max_concurrent_transmission", 1}},
                             false));
  auto highConfig = lowConfig;
  highConfig.set_max_concurrent_transmission(2);
  RDMAControlImpl low(lowConfig);
  RDMAControlImpl high(highConfig);
  ASSERT_OK(low.start());
  ASSERT_OK(high.start());
  const auto acquire = [&](auto &control, uint64_t bytes = 1, Duration timeout = 25_ms) {
    return folly::coro::blockingWait(control.acquireRead(device->id(), port, bytes, timeout));
  };

  {
    auto first = acquire(low);
    ASSERT_OK(first);
    auto second = acquire(high);
    ASSERT_OK(second);
    ASSERT_ERROR(acquire(low), RPCCode::kRequestExpired);
    ASSERT_ERROR(acquire(high), RPCCode::kRequestExpired);
    *first = {};
    ASSERT_ERROR(acquire(low), RPCCode::kRequestExpired);
    *second = {};
    ASSERT_OK(acquire(low));
  }

  // Both clients observe a new node-wide rate even when only one receives the update.
  // A 1 MiB batch at this rate occupies the bucket for several seconds.
  ASSERT_OK(lowConfig.update(
      toml::table{{"max_rdma_write_bandwidth_ratio", 1e-7}, {"max_rdma_write_bandwidth_burst_seconds", 0.0}}));
  ASSERT_OK(acquire(high, 1_MB));
  ASSERT_ERROR(acquire(low, 1_MB), RPCCode::kRequestExpired);
  auto portBucket = NodeSharedRDMABandwidth::open(directory.path().string(),
                                                  device->name(),
                                                  port,
                                                  device->linkSpeedGbps(port) * 125'000'000ull,
                                                  1e-7,
                                                  0.0);
  ASSERT_OK(portBucket);
  ASSERT_FALSE((*portBucket)->reserve(1_MB, 0_ms));
  ASSERT_OK(lowConfig.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.0}}));
  ASSERT_OK(acquire(high, 1_MB));
  ASSERT_ERROR(folly::coro::blockingWait(low.acquireRead(UINT8_MAX, 0, 100, 1_s)), RPCCode::kIBDeviceNotFound);
}

TEST(TestRDMAControl, HotJoinPinsPublishedPolicyAndSharesBandwidthDebt) {
  SetupIB::SetUpTestSuite();
  const auto &device = IBDevice::all().front();
  const auto port = device->ports().begin()->first;
  ASSERT_GT(device->linkSpeedGbps(port), 0);
  folly::test::TemporaryDirectory directory;
  RDMAControlConfig dormantConfig;
  dormantConfig.set_node_shared_directory(Path(directory.path().string()));
  RDMAControlImpl dormant(dormantConfig);
  ASSERT_OK(dormant.start());
  ASSERT_TRUE(dormant.nodeSharedReady());

  auto activeConfig = dormantConfig;
  activeConfig.set_enable_node_shared(true);
  activeConfig.set_max_rdma_write_bandwidth_ratio(0.8);
  activeConfig.set_max_rdma_write_bandwidth_burst_seconds(0.0);
  auto acquire = [&](RDMAControlImpl &control, uint64_t bytes) {
    return folly::coro::blockingWait(control.acquireRead(device->id(), port, bytes, 25_ms));
  };
  {
    RDMAControlImpl active(activeConfig);
    ASSERT_OK(active.start());
    ASSERT_OK(dormantConfig.update(
        toml::table{{"max_rdma_write_bandwidth_ratio", 0.5}, {"max_rdma_write_bandwidth_burst_seconds", 1.0}}));
    ASSERT_OK(dormantConfig.update(toml::table{{"enable_node_shared", true}}));
    ASSERT_OK(acquire(dormant, 1));

    // A concurrency change on the new participant must leave the published ratio and burst intact.
    ASSERT_OK(dormantConfig.update(toml::table{{"max_concurrent_transmission", 32}}));
    RDMAControlImpl peer(activeConfig);
    ASSERT_OK(peer.start());

    // Rejoining an occupied bucket must preserve the reservation made while sharing was off.
    ASSERT_OK(dormantConfig.update(toml::table{{"enable_node_shared", false}}));
    auto oneMinuteAtLineRate = 60 * 125'000'000ull * device->linkSpeedGbps(port);
    ASSERT_OK(acquire(active, oneMinuteAtLineRate));
    ASSERT_OK(dormantConfig.update(toml::table{{"enable_node_shared", true}}));
    ASSERT_ERROR(acquire(dormant, 1), RPCCode::kRequestExpired);
  }

  // Only the hot joiner remains. A new client must still match the policy it pinned.
  auto unlimitedConfig = activeConfig;
  unlimitedConfig.set_max_rdma_write_bandwidth_ratio(0.0);
  RDMAControlImpl unlimited(unlimitedConfig);
  ASSERT_ERROR(unlimited.start(), StatusCode::kInvalidConfig);
}

TEST(TestRDMAControl, LaggingPolicyUpdateKeepsReadsAvailableAndCanCatchUp) {
  SetupIB::SetUpTestSuite();
  const auto &device = IBDevice::all().front();
  const auto port = device->ports().begin()->first;
  ASSERT_GT(device->linkSpeedGbps(port), 0);
  folly::test::TemporaryDirectory directory;
  RDMAControlConfig leadingConfig;
  leadingConfig.set_node_shared_directory(Path(directory.path().string()));
  leadingConfig.set_enable_node_shared(true);
  leadingConfig.set_max_rdma_write_bandwidth_ratio(0.8);
  auto laggingConfig = leadingConfig;
  RDMAControlImpl leading(leadingConfig);
  RDMAControlImpl lagging(laggingConfig);
  ASSERT_OK(leading.start());
  ASSERT_OK(lagging.start());
  ASSERT_OK(leadingConfig.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.7}}));
  ASSERT_OK(leadingConfig.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.6}}));
  ASSERT_OK(laggingConfig.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.7}}));
  ASSERT_OK(folly::coro::blockingWait(lagging.acquireRead(device->id(), port, 1, 1_s)));
  {
    RDMAControlImpl peer(leadingConfig);
    ASSERT_OK(peer.start());
  }

  // Once the lagging participant observes the current policy it can publish the next one.
  ASSERT_OK(laggingConfig.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.6}}));
  ASSERT_OK(laggingConfig.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.4}}));
  RDMAControlImpl peer(laggingConfig);
  ASSERT_OK(peer.start());
}

}  // namespace
}  // namespace hf3fs::net::test
