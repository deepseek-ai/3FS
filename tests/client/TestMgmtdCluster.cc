#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>

#include "common/kv/mem/MemKVEngine.h"
#include "common/monitor/Monitor.h"
#include "meta/service/MetaServer.h"
#include "mgmtd/MgmtdServer.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"
#include "tests/GtestHelpers.h"
#include "tests/client/ClientWithConfig.h"
#include "tests/client/ServerWithConfig.h"

namespace hf3fs::client::tests {
namespace {
class MgmtdClusterTest : public ::testing::Test {
 protected:
  MgmtdClusterTest() = default;
};

#define CO_START_CLIENT(client) \
  co_await (client).start();    \
  co_await folly::coro::co_scope_exit([&]() -> CoTask<void> { co_await (client).stop(); })

struct ClientWithConfig {
  net::Client::Config config;
  std::unique_ptr<net::Client> client;

  Result<Void> init() {
    client = std::make_unique<net::Client>(config);
    return client->start("test");
  }
};

TEST_F(MgmtdClusterTest, testMgmtdServerRestart) {
  const String clusterId = "cluster";
  auto kvEngine = std::make_shared<kv::MemKVEngine>();

  ClientWithConfig client;
  ASSERT_OK(client.init());

  MgmtdServerWithConfig mgmtdServer(clusterId, flat::NodeId(1));
  ASSERT_OK(mgmtdServer.start(kvEngine));

  MgmtdClientWithConfig mgmtdClient(
      clusterId,
      [&client](net::AddressList addr) { return client.client->serdeCtx(std::move(addr)); },
      mgmtdServer.collectAddressList("Mgmtd"));

  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await folly::coro::sleep(std::chrono::milliseconds(500));

    CO_START_CLIENT(*mgmtdClient.client);
    // set chain table
    flat::ChainTableId tableId{1};
    std::vector<flat::ChainSetting> chains;
    std::vector<flat::ChainId> chainIds;
    {
      for (int i = 0, t = 0; i < 10; ++i) {
        flat::ChainSetting chain;
        chain.chainId = flat::ChainId((tableId << 16) + i + 1);
        for (int j = 0; j < 3; ++j) {
          flat::ChainTargetSetting target;
          target.targetId = flat::TargetId(++t);
          chain.targets.push_back(target);
        }
        chainIds.push_back(chain.chainId);
        chains.push_back(std::move(chain));
      }

      CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChains(flat::UserInfo{}, chains));
      CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChainTable(flat::UserInfo{}, tableId, chainIds, ""));
      CO_AWAIT_ASSERT_OK(mgmtdClient->refreshRoutingInfo(false));

      auto ri = mgmtdClient->getRoutingInfo();
      CO_ASSERT_TRUE(ri && ri->raw());

      for (const auto &c : chains) {
        auto ci = ri->getChain(c.chainId);
        CO_ASSERT_TRUE(ci);
        CO_ASSERT_EQ(ci->chainId, c.chainId);
      }
    }
    // restart mgmtd, expect chain table exists
    {
      CO_ASSERT_OK(mgmtdServer.restart(kvEngine));
      auto ri = mgmtdClient->getRoutingInfo();
      CO_ASSERT_TRUE(ri && ri->raw());

      for (const auto &c : chains) {
        auto ci = ri->getChain(c.chainId);
        CO_ASSERT_TRUE(ci);
        CO_ASSERT_EQ(ci->chainId, c.chainId);
      }
    }
  }());
}
// End-to-end: the client asks for payload-only compression (CompressPayload flag), mgmtd serves the
// routing info from its compressed-payload cache (writeCompressedPayloadResponse), and the client
// transparently decompresses the payload before deserialization.
TEST_F(MgmtdClusterTest, testGetRoutingInfoPayloadOnlyCompression) {
  const String clusterId = "cluster";
  auto kvEngine = std::make_shared<kv::MemKVEngine>();

  ClientWithConfig client;
  client.config.set_default_compression_level(1);
  client.config.set_default_compression_threshold(0_B);
  client.config.set_default_compress_payload_only(true);
  ASSERT_OK(client.init());

  MgmtdServerWithConfig mgmtdServer(clusterId, flat::NodeId(1));
  // Make sure the (small) routing info of this test exceeds the server-side compression threshold.
  for (size_t i = 0; i < mgmtdServer.config.base().groups_length(); ++i) {
    mgmtdServer.config.base().groups(i).processor().set_response_compression_threshold(0_B);
  }
  ASSERT_OK(mgmtdServer.start(kvEngine));

  MgmtdClientWithConfig mgmtdClient(
      clusterId,
      [&client](net::AddressList addr) { return client.client->serdeCtx(std::move(addr)); },
      mgmtdServer.collectAddressList("Mgmtd"));

  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await folly::coro::sleep(std::chrono::milliseconds(500));

    CO_START_CLIENT(*mgmtdClient.client);
    // set chain table
    flat::ChainTableId tableId{1};
    std::vector<flat::ChainSetting> chains;
    std::vector<flat::ChainId> chainIds;
    for (int i = 0, t = 0; i < 10; ++i) {
      flat::ChainSetting chain;
      chain.chainId = flat::ChainId((tableId << 16) + i + 1);
      for (int j = 0; j < 3; ++j) {
        flat::ChainTargetSetting target;
        target.targetId = flat::TargetId(++t);
        chain.targets.push_back(target);
      }
      chainIds.push_back(chain.chainId);
      chains.push_back(std::move(chain));
    }

    CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChains(flat::UserInfo{}, chains));
    CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChainTable(flat::UserInfo{}, tableId, chainIds, ""));

    // Fetch the full routing info twice: the first request builds the compressed-payload cache, the
    // second one is served straight from it.
    for (int round = 0; round < 2; ++round) {
      CO_AWAIT_ASSERT_OK(mgmtdClient->refreshRoutingInfo(/*force=*/true));

      auto ri = mgmtdClient->getRoutingInfo();
      CO_ASSERT_TRUE(ri && ri->raw());
      for (const auto &c : chains) {
        auto ci = ri->getChain(c.chainId);
        CO_ASSERT_TRUE(ci);
        CO_ASSERT_EQ(ci->chainId, c.chainId);
      }
    }
  }());
}

// A count metric since the last call, by instance.
std::map<String, int64_t> collectCounts(std::string_view name) {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  std::map<String, int64_t> counts;
  for (const auto &sample : samples) {
    if (sample.name != name || !sample.isNumber()) continue;
    if (auto it = sample.tags.find("instance"); it != sample.tags.end()) counts[it->second] += sample.number();
  }
  return counts;
}

// End-to-end, with real servers sharing one kv store: a follower mgmtd answers GetRoutingInfo for
// requests that allow it, from what the primary sends it (real serialization, the response caches,
// the per-request timeouts); a MgmtdClient's auto refresh is answered by the follower; after the
// primary stops the follower refuses until a new primary is there, which the restarted old primary
// then follows.
TEST_F(MgmtdClusterTest, testFollowerAnswersGetRoutingInfo) {
  const String clusterId = "cluster";
  auto kvEngine = std::make_shared<kv::MemKVEngine>();

  ClientWithConfig client;
  // Payload-only compression: the follower serves its compressed-payload cache.
  client.config.set_default_compression_level(1);
  client.config.set_default_compression_threshold(0_B);
  client.config.set_default_compress_payload_only(true);
  ASSERT_OK(client.init());
  auto ctxCreator = [&client](net::AddressList addrs) { return client.client->serdeCtx(std::move(addrs)); };

  auto makeServer = [&](uint32_t nodeId) {
    auto server = std::make_unique<MgmtdServerWithConfig>(clusterId, flat::NodeId(nodeId));
    auto &service = server->config.service();
    // A short lease: the follower takes over soon after the primary stops.
    service.set_lease_length(5_s);
    service.set_suspicious_lease_interval(1_s);
    service.set_extend_lease_interval(300_ms);
    service.set_send_heartbeat_interval(200_ms);
    service.set_bump_routing_info_version_interval(200_ms);
    service.set_routing_info_relay_upstream_timeout(2_s);
    for (size_t i = 0; i < server->config.base().groups_length(); ++i) {
      server->config.base().groups(i).processor().set_response_compression_threshold(0_B);
    }
    return server;
  };
  auto first = makeServer(1);
  auto second = makeServer(2);
  ASSERT_OK(first->start(kvEngine));  // takes the lease

  MgmtdClientWithConfig mgmtdClient(clusterId, ctxCreator, first->collectAddressList("Mgmtd"));
  stubs::RealStubFactory<mgmtd::MgmtdServiceStub> stubFactory(ctxCreator);
  auto ask =
      [&](MgmtdServerWithConfig &server, uint32_t version, bool allowFollower) -> CoTryTask<mgmtd::GetRoutingInfoRsp> {
    auto stub = stubFactory.create(net::AddressList::from(server.collectAddressList("Mgmtd")));
    co_return co_await stub->getRoutingInfoWithTimeout(
        mgmtd::GetRoutingInfoReq::create(clusterId, flat::RoutingInfoVersion(version), flat::UserInfo{}, allowFollower),
        10_s,
        false);
  };
  // The version `server` serves as primary, 0 if it is not the primary.
  auto primaryVersion = [&](MgmtdServerWithConfig &server) -> CoTask<uint32_t> {
    auto rsp = co_await ask(server, 0, false);
    co_return rsp && rsp->info ? rsp->info->routingInfoVersion.toUnderType() : 0;
  };

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*mgmtdClient.client);
    flat::ChainTableId tableId{1};
    std::vector<flat::ChainSetting> chains;
    std::vector<flat::ChainId> chainIds;
    for (int i = 0, t = 0; i < 10; ++i) {
      flat::ChainSetting chain;
      chain.chainId = flat::ChainId((tableId << 16) + i + 1);
      for (int j = 0; j < 3; ++j) {
        flat::ChainTargetSetting target;
        target.targetId = flat::TargetId(++t);
        chain.targets.push_back(target);
      }
      chainIds.push_back(chain.chainId);
      chains.push_back(std::move(chain));
    }
    CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChains(flat::UserInfo{}, chains));
    CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChainTable(flat::UserInfo{}, tableId, chainIds, ""));

    // The second mgmtd joins as a follower. Wait until the routing info shows it connected, which is
    // also the last version change it causes.
    CO_ASSERT_OK(co_await mgmtdClient.rawClient->registerNode(flat::UserInfo{}, second->nodeId, flat::NodeType::MGMTD));
    CO_ASSERT_OK(second->start(kvEngine));
    auto followerConnected = [&] {
      auto ri = mgmtdClient->getRoutingInfo();
      auto *node = ri && ri->raw() ? ri->raw()->getNode(second->nodeId) : nullptr;
      return node && node->status == flat::NodeStatus::HEARTBEAT_CONNECTED;
    };
    for (int i = 0; i < 100 && !followerConnected(); ++i) {
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
      CO_AWAIT_ASSERT_OK(mgmtdClient->refreshRoutingInfo(false));
    }
    CO_ASSERT_TRUE(followerConnected());
    auto v = co_await primaryVersion(*first);
    CO_ASSERT_GT(v, 1);

    // Refused as before: a request that does not allow a follower, and a force refresh.
    CO_ASSERT_ERROR(co_await ask(*second, v, false), MgmtdCode::kNotPrimary);
    CO_ASSERT_ERROR(co_await ask(*second, 0, true), MgmtdCode::kNotPrimary);

    // Answered like the primary. The second snapshot comes from the follower's response cache.
    collectCounts("MgmtdService.RoutingInfoRelayAnswer");
    for (int round = 0; round < 2; ++round) {
      auto rsp = co_await ask(*second, 1, true);
      CO_ASSERT_OK(rsp);
      CO_ASSERT_TRUE(rsp->info != nullptr);
      CO_ASSERT_EQ(rsp->info->routingInfoVersion, flat::RoutingInfoVersion(v));
      CO_ASSERT_EQ(rsp->info->chains.size(), chains.size());
      for (const auto &c : chains) CO_ASSERT_TRUE(rsp->info->getChain(c.chainId) != nullptr);
      CO_ASSERT_TRUE(rsp->info->getNode(second->nodeId) != nullptr);
    }
    {
      auto rsp = co_await ask(*second, v, true);
      CO_ASSERT_OK(rsp);
      CO_ASSERT_TRUE(rsp->info == nullptr);
      CO_ASSERT_ERROR(co_await ask(*second, v + 1, true), MgmtdCode::kNotPrimary);
      CO_ASSERT_EQ(collectCounts("MgmtdService.RoutingInfoRelayAnswer"),
                   (std::map<String, int64_t>{{"snapshot", 2}, {"null", 1}, {"hint_ahead", 1}}));
    }

    // The auto refresh of a MgmtdClient goes to the follower.
    mgmtdClient.config.set_routing_info_relay_timeout(5_s);
    collectCounts("MgmtdClient.RoutingInfoRelay");
    CO_ASSERT_OK(co_await mgmtdClient.rawClient->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(collectCounts("MgmtdClient.RoutingInfoRelay"), (std::map<String, int64_t>{{"null", 1}}));

    // The primary moves on: the next request to the follower gets the new version.
    chainIds.pop_back();
    CO_ASSERT_OK(co_await mgmtdClient.rawClient->setChainTable(flat::UserInfo{}, tableId, chainIds, ""));
    auto v2 = co_await primaryVersion(*first);
    CO_ASSERT_GT(v2, v);
    {
      auto rsp = co_await ask(*second, v, true);
      CO_ASSERT_OK(rsp);
      CO_ASSERT_TRUE(rsp->info != nullptr);
      CO_ASSERT_EQ(rsp->info->routingInfoVersion, flat::RoutingInfoVersion(v2));
      CO_ASSERT_OK(co_await mgmtdClient.rawClient->autoRefreshRoutingInfoForTest());
      CO_ASSERT_EQ(mgmtdClient->getRoutingInfo()->raw()->routingInfoVersion, flat::RoutingInfoVersion(v2));
      CO_ASSERT_EQ(collectCounts("MgmtdClient.RoutingInfoRelay"), (std::map<String, int64_t>{{"snapshot", 1}}));
    }

    // The primary stops: the follower has nobody to confirm with and refuses.
    first->stop();
    CO_ASSERT_ERROR(co_await ask(*second, v2, true), MgmtdCode::kNotPrimary);

    // The second mgmtd takes over; the restarted first one follows it and serves its routing info.
    uint32_t v3 = 0;
    for (int i = 0; i < 300 && v3 == 0; ++i) {
      co_await folly::coro::sleep(std::chrono::milliseconds(100));
      v3 = co_await primaryVersion(*second);
    }
    CO_ASSERT_GT(v3, v2);
    CO_ASSERT_OK(first->start(kvEngine));
    Result<mgmtd::GetRoutingInfoRsp> rsp = makeError(MgmtdCode::kNotPrimary);
    for (int i = 0; i < 100 && !rsp; ++i) {
      if (i > 0) co_await folly::coro::sleep(std::chrono::milliseconds(100));
      rsp = co_await ask(*first, v2, true);
    }
    CO_ASSERT_OK(rsp);
    CO_ASSERT_TRUE(rsp->info != nullptr);
    CO_ASSERT_GE(rsp->info->routingInfoVersion, flat::RoutingInfoVersion(v3));
    CO_ASSERT_EQ(rsp->info->chains.size(), chains.size());
    CO_ASSERT_ERROR(co_await ask(*first, v2, false), MgmtdCode::kNotPrimary);
  }());
}
}  // namespace
}  // namespace hf3fs::client::tests
