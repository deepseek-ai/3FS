#include <atomic>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "client/meta/MetaClientImpl.h"
#include "common/net/Server.h"
#include "fbs/meta/MockService.h"
#include "fuse/FuseConfig.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {

TEST(TestMetaClientNetwork, FuseTransportSettingsAreIndependentAndHotUpdatable) {
  fuse::FuseConfig config;
  const auto &network = config.meta().net_client();
  EXPECT_TRUE(network.default_report_metrics());
  EXPECT_TRUE(network.io_worker().read_write_rdma_in_event_thread());
  EXPECT_TRUE(network.processor().unpack_msg_in_current_thread());
  EXPECT_EQ(network.io_worker().num_event_loop(), 1);
  EXPECT_EQ(network.io_worker().transport_pool().max_connections(), 1);
  ASSERT_OK(config.atomicallyUpdate(std::string_view(R"(
    meta.net_client.default_report_metrics = false
    meta.net_client.io_worker.read_write_rdma_in_event_thread = false
    meta.net_client.processor.unpack_msg_in_current_thread = false
    meta.net_client.io_worker.transport_pool.max_connections = 2
  )"),
                                    true));
  EXPECT_FALSE(network.default_report_metrics());
  EXPECT_FALSE(network.io_worker().read_write_rdma_in_event_thread());
  EXPECT_FALSE(network.processor().unpack_msg_in_current_thread());
  EXPECT_EQ(network.io_worker().transport_pool().max_connections(), 2);
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("meta.net_client.io_worker.num_event_loop = 2"), true));
  EXPECT_EQ(network.io_worker().num_event_loop(), 1);
  EXPECT_EQ(config.client().io_worker().num_event_loop(), 1);
  EXPECT_EQ(config.client().io_worker().transport_pool().max_connections(), 1);
}

TEST(TestMetaClientNetwork, OwnedClientRejectsExternalStartBeforeAndAfterStop) {
  meta::client::MetaClientImpl::Config config;
  auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({}, 0, 0);
  auto result = meta::client::MetaClientImpl::create(ClientId::random(), config, mgmtd, nullptr, true);
  ASSERT_OK(result);
  auto client = std::move(*result);

  CPUExecutorGroup external(1, "UnusedMetaExecutor");
  external.join();
  // Rejected calls must never submit work to the supplied (already joined) executor.
  client->start(external);
  client->stop();
  client->start(external);
  client->stop();
}

TEST(TestMetaClientNetwork, OwnedClientFlushesAtimeBeforeStoppingTransport) {
  struct Service : meta::MockMetaService {
    std::atomic<uint32_t> calls{0};
    folly::Synchronized<std::vector<meta::InodeId>> reported;

    CoTryTask<meta::TestRpcRsp> testRpc(serde::CallContext &, const meta::TestRpcReq &) override {
      ++calls;
      co_return meta::TestRpcRsp{};
    }

    CoTryTask<meta::BatchUpdateAtimeRsp> batchUpdateAtime(serde::CallContext &,
                                                          const meta::BatchUpdateAtimeReq &req) override {
      auto ids = reported.wlock();
      ids->insert(ids->end(), req.inodes.begin(), req.inodes.end());
      co_return meta::BatchUpdateAtimeRsp{};
    }
  };

  net::Server::Config serverConfig;
  serverConfig.set_groups_length(1);
  serverConfig.groups(0).set_network_type(net::Address::TCP);
  serverConfig.groups(0).set_services({"MetaSerde"});
  net::Server server(serverConfig);
  auto service = std::make_shared<Service>();
  ASSERT_OK(server.setup());
  ASSERT_OK(server.addSerdeService(service));
  ASSERT_OK(server.start());

  auto mgmtd = hf3fs::tests::FakeMgmtdClient::create({}, 1, 0);
  auto routing = mgmtd->cloneRoutingInfo();
  routing->raw()->nodes.begin()->second.app.serviceGroups = server.getServiceGroupInfos();
  mgmtd->setRoutingInfo(std::move(routing));

  meta::client::MetaClientImpl::Config config;
  config.set_network_type(net::Address::TCP);
  config.retry_default().set_retry_total_time(1_s);
  config.atime_collector().set_enable(true);
  config.atime_collector().set_check_interval(1_h);
  // BackgroundRunner runs once immediately. Prevent that first scan from flushing
  // even when it races reportAtime(), so only shutdown can deliver the inode.
  config.atime_collector().set_flush_min_count(1000);
  config.atime_collector().set_flush_max_delay(36500_d);

  for (bool explicitStop : {true, false}) {
    SCOPED_TRACE(explicitStop);
    service->reported.wlock()->clear();
    auto result = meta::client::MetaClientImpl::create(ClientId::random(), config, mgmtd, nullptr, true);
    ASSERT_OK(result);
    auto client = std::move(*result);
    ASSERT_OK(folly::coro::blockingWait(client->testRpc()));
    const auto inode = meta::InodeId(123);
    ASSERT_TRUE(client->reportAtime(inode));
    EXPECT_TRUE(service->reported.rlock()->empty());
    if (explicitStop) {
      client->stop();
      client->stop();
    }
    client.reset();
    EXPECT_EQ(*service->reported.rlock(), std::vector<meta::InodeId>{inode});
  }
  EXPECT_EQ(service->calls.load(), 2);
}

}  // namespace hf3fs::test
