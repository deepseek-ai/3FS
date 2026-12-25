#include <atomic>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <set>
#include <stdexcept>
#include <thread>

#include "client/mgmtd/MgmtdClient.h"
#include "client/mgmtd/MgmtdClientCooldown.h"
#include "common/monitor/Monitor.h"
#include "fbs/mgmtd/NodeConversion.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::client::tests {
namespace {
class MgmtdClientTest : public ::testing::Test {
 protected:
  MgmtdClientTest() {}
};

TEST_F(MgmtdClientTest, testHeartbeatFailureCallbackIsEdgeTriggeredAndThreadSafe) {
  detail::MgmtdClientHeartbeatMonitor monitor;
  auto start = RelativeTime(std::chrono::seconds(10));
  monitor.reset(start);

  std::atomic<uint32_t> callbackCount{0};
  std::atomic<int64_t> callbackElapsed{0};
  std::atomic<int64_t> callbackThreshold{0};
  monitor.setCallback([&](Duration elapsed, Duration threshold) {
    callbackElapsed = elapsed.count();
    callbackThreshold = threshold.count();
    ++callbackCount;
  });

  std::atomic<uint32_t> firstFailureCount{0};
  std::vector<std::thread> threads;
  for (size_t i = 0; i < 16; ++i) {
    threads.emplace_back([&] {
      auto result = monitor.check(start + 2_s, 1_s);
      EXPECT_TRUE(result.overdue);
      if (result.firstFailure) {
        EXPECT_TRUE(result.failureHandled);
        ++firstFailureCount;
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  EXPECT_EQ(firstFailureCount.load(), 1);
  EXPECT_EQ(callbackCount.load(), 1);
  EXPECT_EQ(callbackElapsed.load(), (2_s).count());
  EXPECT_EQ(callbackThreshold.load(), (1_s).count());

  auto repeated = monitor.check(start + 3_s, 1_s);
  EXPECT_TRUE(repeated.overdue);
  EXPECT_FALSE(repeated.firstFailure);
  EXPECT_TRUE(repeated.failureHandled);
  EXPECT_EQ(callbackCount.load(), 1);

  auto nextSuccess = start + 4_s;
  monitor.reset(nextSuccess);
  auto healthy = monitor.check(nextSuccess + 500_ms, 1_s);
  EXPECT_FALSE(healthy.overdue);
  EXPECT_FALSE(healthy.firstFailure);
  auto nextFailure = monitor.check(nextSuccess + 2_s, 1_s);
  EXPECT_TRUE(nextFailure.overdue);
  EXPECT_TRUE(nextFailure.firstFailure);
  EXPECT_EQ(callbackCount.load(), 2);
}

TEST_F(MgmtdClientTest, testHeartbeatFailureCallbackExceptionIsContained) {
  detail::MgmtdClientHeartbeatMonitor monitor;
  auto start = RelativeTime(std::chrono::seconds(10));
  monitor.reset(start);

  std::atomic<uint32_t> callbackCount{0};
  monitor.setCallback([&](Duration, Duration) {
    ++callbackCount;
    throw std::runtime_error("expected callback failure");
  });

  detail::MgmtdClientHeartbeatMonitor::CheckResult first;
  EXPECT_NO_THROW(first = monitor.check(start + 2_s, 1_s));
  EXPECT_TRUE(first.overdue);
  EXPECT_TRUE(first.firstFailure);
  EXPECT_FALSE(first.failureHandled);
  EXPECT_EQ(callbackCount.load(), 1);

  auto repeated = monitor.check(start + 3_s, 1_s);
  EXPECT_TRUE(repeated.overdue);
  EXPECT_FALSE(repeated.firstFailure);
  EXPECT_EQ(callbackCount.load(), 1);
}

#define CO_START_CLIENT(client) \
  co_await (client).start();    \
  co_await folly::coro::co_scope_exit([&]() -> CoTask<void> { co_await (client).stop(); })

std::vector<std::pair<String, String>> convert(const std::vector<std::pair<String, net::Address>> &v) {
  std::vector<std::pair<String, String>> ret;
  for (const auto &[method, addr] : v) {
    ret.emplace_back(method, addr.toString());
  }
  std::sort(ret.begin(), ret.end());
  return ret;
}

#define CO_ASSERT_RECORDS_EQ(expectedRecords)      \
  do {                                             \
    auto _expected = convert(expectedRecords);     \
    auto _actual = convert(Machine::visitRecords); \
    CO_ASSERT_EQ(_actual, _expected);              \
  } while (false)

flat::PersistentNodeInfo makePrimary(flat::NodeId id, net::Address addr) {
  flat::PersistentNodeInfo info;
  info.nodeId = id;
  flat::ServiceGroupInfo sgi;
  sgi.services.insert("Mgmtd");
  sgi.endpoints.push_back(addr);
  info.serviceGroups.push_back(sgi);
  return info;
}

struct Machine {
  Machine(flat::NodeId id, std::vector<net::Address> addrs) {
    selfInfo = makePrimary(id, addrs[0]);
    for (size_t i = 1; i < addrs.size(); ++i) {
      selfInfo.serviceGroups[0].endpoints.push_back(addrs[i]);
    }
  }

  std::unique_ptr<mgmtd::DummyMgmtdServiceStub> createStub(net::Address addr) {
    const auto &endpoints = selfInfo.serviceGroups[0].endpoints;
    auto it = std::find(endpoints.begin(), endpoints.end(), addr);
    if (it == endpoints.end()) return nullptr;

    auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
    stub->set_getPrimaryMgmtdFunc([this, addr](const mgmtd::GetPrimaryMgmtdReq &) -> Result<mgmtd::GetPrimaryMgmtdRsp> {
          visitRecords.emplace_back("GetPrimaryMgmtd", addr);
          if (primary.hasError())
            return makeError(primary.error());
          else if (*primary)
            return mgmtd::GetPrimaryMgmtdRsp::create(**primary);
          return mgmtd::GetPrimaryMgmtdRsp::create(std::nullopt);
        })
        .set_getRoutingInfoFunc([this, addr](const mgmtd::GetRoutingInfoReq &) -> Result<mgmtd::GetRoutingInfoRsp> {
          visitRecords.emplace_back("GetRoutingInfo", addr);
          if (primary.hasError()) return makeError(primary.error());
          if (!*primary) return makeError(MgmtdCode::kNotPrimary);
          if (**primary != selfInfo) return makeError(MgmtdCode::kNotPrimary, fmt::format("{}", (*primary)->nodeId));
          if (routingInfo.hasError()) return makeError(routingInfo.error());
          if (*routingInfo) {
            return mgmtd::GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(**routingInfo));
          }
          return mgmtd::GetRoutingInfoRsp::create(nullptr);
        });
    return stub;
  }

  flat::PersistentNodeInfo selfInfo;
  Result<flat::PersistentNodeInfo *> primary = makeError(RPCCode::kConnectFailed);
  Result<flat::RoutingInfo *> routingInfo = makeError(RPCCode::kConnectFailed);
  static std::vector<std::pair<String, net::Address>> visitRecords;
};

std::vector<std::pair<String, net::Address>> Machine::visitRecords;

TEST_F(MgmtdClientTest, testStartStopWithWrongConfig) {
  MgmtdClient::Config config;
  config.set_auto_refresh_interval(1_ms);
  config.set_auto_heartbeat_interval(1_ms);
  MgmtdClient client("", nullptr, config);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    co_await folly::coro::sleep(std::chrono::milliseconds(100));
  }());
}

TEST_F(MgmtdClientTest, testRepetitiveStartStop) {
  MgmtdClient::Config config;
  config.set_auto_refresh_interval(1_ms);
  config.set_auto_heartbeat_interval(1_ms);
  MgmtdClient client("", nullptr, config);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    co_await folly::coro::sleep(std::chrono::milliseconds(10));
    co_await client.stop();

    co_await client.start();
    co_await folly::coro::sleep(std::chrono::milliseconds(10));
    co_await client.stop();

    co_await client.start();
    co_await folly::coro::sleep(std::chrono::milliseconds(10));
    co_await client.stop();
  }());
}

TEST_F(MgmtdClientTest, testGetRoutingInfoBeforeStart) {
  MgmtdClient::Config config;
  MgmtdClient client("", nullptr, config);
  auto info = client.getRoutingInfo();
  ASSERT_TRUE(!info);
}

net::Address ada = net::Address::from("127.0.0.1:8080").value();
net::Address adb = net::Address::from("192.168.0.1:9000").value();
net::Address adc = net::Address::from("192.0.2.28:10001").value();
net::Address add = net::Address::from("192.0.2.38:8800").value();
net::Address ade;  // invalid addr
net::Address adf = net::Address::from("RDMA://127.0.0.1:8080").value();
net::Address adg = net::Address::from("RDMA://192.168.0.1:9000").value();
net::Address adh = net::Address::from("RDMA://192.0.2.28:10001").value();
net::Address adi = net::Address::from("RDMA://192.0.2.38:8800").value();
net::Address adj = net::Address::from("192.0.2.38:10101").value();

TEST_F(MgmtdClientTest, testWhenNoPrimary) {
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) {
      return std::make_unique<mgmtd::DummyMgmtdServiceStub>();
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({ada, adb, adc});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), MgmtdClientCode::kPrimaryMgmtdNotFound);
    CO_ASSERT_TRUE(!client.getRoutingInfo());
  }());
}

TEST_F(MgmtdClientTest, testInvalidAddress) {
  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({ada, ade});
  MgmtdClient client("", nullptr, config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), StatusCode::kInvalidConfig);
  }());
}

TEST_F(MgmtdClientTest, testAddressTypeMismatch) {
  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({ada, adf});
  config.set_network_type(net::Address::TCP);
  MgmtdClient client("", nullptr, config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), StatusCode::kInvalidConfig);
  }());
}

TEST_F(MgmtdClientTest, testWhenLastIsPrimary) {
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      if (addr == adc) {
        stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
              return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), adc));
            })
            .set_getRoutingInfoFunc(
                [](const mgmtd::GetRoutingInfoReq &) { return mgmtd::GetRoutingInfoRsp::create(nullptr); });
      }
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({ada, adb, adc});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    auto ri = client.getRoutingInfo();
    CO_ASSERT_TRUE(ri);
    CO_ASSERT_TRUE(!ri->raw());
  }());
}

TEST_F(MgmtdClientTest, testWhenPrimaryNotInConfig) {
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      if (addr == adc) {
        stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
          return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), add));
        });
      } else if (addr == add) {
        stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
              return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), add));
            })
            .set_getRoutingInfoFunc(
                [](const mgmtd::GetRoutingInfoReq &) { return mgmtd::GetRoutingInfoRsp::create(nullptr); });
      }
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({ada, adb, adc});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    auto ri = client.getRoutingInfo();
    CO_ASSERT_TRUE(ri);
    CO_ASSERT_TRUE(!ri->raw());
  }());
}

TEST_F(MgmtdClientTest, testWhenGetPrimaryLoop) {
  std::vector<net::Address> addresses = {ada, adb, adc};
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::vector<net::Address> addresses;

    explicit StubFactory(std::vector<net::Address> v)
        : addresses(std::move(v)) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      for (size_t i = 0; i < addresses.size(); ++i) {
        if (addr == addresses[i]) {
          if (i + 1 == addresses.size()) {
            stub->set_getPrimaryMgmtdFunc([this](const mgmtd::GetPrimaryMgmtdReq &) {
              return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), addresses[0]));
            });
          } else {
            stub->set_getPrimaryMgmtdFunc([this, i](const mgmtd::GetPrimaryMgmtdReq &) {
              return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(i + 2), addresses[i + 1]));
            });
          }
          break;
        }
      }
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses(addresses);
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(addresses), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), MgmtdClientCode::kPrimaryMgmtdNotFound);
    CO_ASSERT_TRUE(!client.getRoutingInfo());
  }());
}

TEST_F(MgmtdClientTest, testRetryOnRefreshFail) {
  std::vector<net::Address> addresses = {ada, adb, adc};
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    int counta = 0;
    int countb = 0;

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      if (addr == ada) {
        stub->set_getPrimaryMgmtdFunc([this](const mgmtd::GetPrimaryMgmtdReq &) -> Result<mgmtd::GetPrimaryMgmtdRsp> {
              if (++counta == 1) {
                return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), ada));
              } else {
                return makeError(RPCCode::kConnectFailed);
              }
            })
            .set_getRoutingInfoFunc([this](const mgmtd::GetRoutingInfoReq &) -> Result<mgmtd::GetRoutingInfoRsp> {
              if (++countb == 1)
                return mgmtd::GetRoutingInfoRsp::create(nullptr);
              else
                return makeError(RPCCode::kConnectFailed);
            });
      } else if (addr == adb) {
        stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
              return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(2), adb));
            })
            .set_getRoutingInfoFunc([](const mgmtd::GetRoutingInfoReq &) {
              flat::RoutingInfo ri;
              ri.routingInfoVersion = flat::RoutingInfoVersion(2);
              return mgmtd::GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(std::move(ri)));
            });
      }
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses(addresses);
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    auto ri = client.getRoutingInfo();
    CO_ASSERT_TRUE(ri && !ri->raw());
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    ri = client.getRoutingInfo();
    CO_ASSERT_TRUE(ri && ri->raw());
    CO_ASSERT_EQ(ri->raw()->routingInfoVersion, flat::RoutingInfoVersion(2));
  }());
}

TEST_F(MgmtdClientTest, testRefreshRoutingInfoCallback) {
  std::vector<net::Address> addresses = {ada};
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) {
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
            return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), ada));
          })
          .set_getRoutingInfoFunc([](const mgmtd::GetRoutingInfoReq &req) {
            flat::RoutingInfo ri;
            ri.routingInfoVersion = flat::RoutingInfoVersion(req.routingInfoVersion + 1);
            return mgmtd::GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(std::move(ri)));
          });
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses(addresses);
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  std::vector<std::shared_ptr<RoutingInfo>> ris;
  client.addRoutingInfoListener("test", [&](std::shared_ptr<RoutingInfo> ri) { ris.push_back(std::move(ri)); });

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    for (int i = 0; i < 10; ++i) CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
  }());

  ASSERT_EQ(ris.size(), 10);
  for (int i = 0; i < 10; ++i) {
    const auto &ri = ris[i];
    ASSERT_TRUE(ri && ri->raw());
    ASSERT_EQ(ri->raw()->routingInfoVersion, flat::RoutingInfoVersion(i + 1));
    if (i > 0) ASSERT_TRUE(ri->lastRefreshTime() > ris[i - 1]->lastRefreshTime());
  }
}

TEST_F(MgmtdClientTest, testRoutingInfoListenerThrows) {
  std::vector<net::Address> addresses = {ada};
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) {
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
            return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), ada));
          })
          .set_getRoutingInfoFunc([](const mgmtd::GetRoutingInfoReq &req) {
            flat::RoutingInfo ri;
            ri.routingInfoVersion = flat::RoutingInfoVersion(req.routingInfoVersion + 1);
            return mgmtd::GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(std::move(ri)));
          });
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses(addresses);
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  int calls = 0;
  client.addRoutingInfoListener("test", [&](std::shared_ptr<RoutingInfo>) {
    if (++calls == 1) throw std::runtime_error("injected");
  });

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), StatusCode::kUnknown);
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
  }());

  ASSERT_EQ(calls, 2);
}

TEST_F(MgmtdClientTest, testDiscardIncompleteRoutingInfoDuringBootstrapping) {
  Machine::visitRecords.clear();
  Machine mc(flat::NodeId(3), {adj});

  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    Machine *machine;

    explicit StubFactory(Machine *m)
        : machine(m) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      return machine->createStub(addrs.front());
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({adj});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  config.set_network_type(net::Address::TCP);
  // by default clients must be protected from incomplete bootstrapping snapshots
  ASSERT_FALSE(config.accept_incomplete_routing_info_during_mgmtd_bootstrapping());
  MgmtdClient client("", std::make_unique<StubFactory>(&mc), config);

  flat::RoutingInfo ri;
  ri.routingInfoVersion = flat::RoutingInfoVersion(1);
  ri.bootstrapping = true;
  ri.nodes[mc.selfInfo.nodeId] = flat::toNode(mc.selfInfo);  // status = HEARTBEAT_CONNECTING
  // a SERVING target whose location is not backfilled yet (nodeId = null)
  const auto targetId = flat::TargetId(101);
  auto &target = ri.targets[targetId];
  target.targetId = targetId;
  target.publicState = flat::PublicTargetState::SERVING;
  target.localState = flat::LocalTargetState::OFFLINE;
  target.nodeId = std::nullopt;

  folly::coro::blockingWait([&]() -> CoTask<void> {
    mc.primary = &mc.selfInfo;
    mc.routingInfo = &ri;
    CO_START_CLIENT(client);

    // the first snapshot is accepted even if incomplete: a freshly started client
    // must not be left without routing info during mgmtd bootstrap.
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    auto info = client.getRoutingInfo();
    CO_ASSERT_TRUE(info && info->raw());
    CO_ASSERT_EQ(info->raw()->routingInfoVersion, flat::RoutingInfoVersion(1));
    CO_ASSERT_TRUE(info->raw()->getTarget(targetId) != nullptr);
    CO_ASSERT_FALSE(info->raw()->getTarget(targetId)->nodeId.has_value());

    // a complete snapshot (all nodes heartbeated, locations backfilled) is accepted.
    ri.routingInfoVersion = flat::RoutingInfoVersion(2);
    ri.bootstrapping = false;
    ri.nodes[mc.selfInfo.nodeId].status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    target.nodeId = mc.selfInfo.nodeId;
    target.localState = flat::LocalTargetState::UPTODATE;
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    info = client.getRoutingInfo();
    CO_ASSERT_TRUE(info && info->raw());
    CO_ASSERT_EQ(info->raw()->routingInfoVersion, flat::RoutingInfoVersion(2));
    CO_ASSERT_EQ(info->raw()->getTarget(targetId)->nodeId, mc.selfInfo.nodeId);

    // mgmtd restarts: the new lease resets the target location to null and flags
    // bootstrapping again. the incomplete snapshot is discarded; the client keeps
    // the previous complete snapshot with a valid target nodeId.
    ri.routingInfoVersion = flat::RoutingInfoVersion(3);
    ri.bootstrapping = true;
    ri.nodes[mc.selfInfo.nodeId].status = flat::NodeStatus::HEARTBEAT_CONNECTING;
    target.nodeId = std::nullopt;
    target.localState = flat::LocalTargetState::OFFLINE;
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    info = client.getRoutingInfo();
    CO_ASSERT_TRUE(info && info->raw());
    CO_ASSERT_EQ(info->raw()->routingInfoVersion, flat::RoutingInfoVersion(2));
    CO_ASSERT_TRUE(info->raw()->getTarget(targetId) != nullptr);
    CO_ASSERT_EQ(info->raw()->getTarget(targetId)->nodeId, mc.selfInfo.nodeId);

    // once no node is connecting, the snapshot is accepted even if still bootstrapping,
    // and the backfilled target location becomes visible again.
    ri.routingInfoVersion = flat::RoutingInfoVersion(4);
    ri.nodes[mc.selfInfo.nodeId].status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    target.nodeId = mc.selfInfo.nodeId;
    target.localState = flat::LocalTargetState::UPTODATE;
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    info = client.getRoutingInfo();
    CO_ASSERT_TRUE(info && info->raw());
    CO_ASSERT_EQ(info->raw()->routingInfoVersion, flat::RoutingInfoVersion(4));
    CO_ASSERT_EQ(info->raw()->getTarget(targetId)->nodeId, mc.selfInfo.nodeId);

    // hot-updating the option to true accepts incomplete snapshots (admin behavior).
    ri.routingInfoVersion = flat::RoutingInfoVersion(5);
    ri.nodes[mc.selfInfo.nodeId].status = flat::NodeStatus::HEARTBEAT_CONNECTING;
    target.nodeId = std::nullopt;
    config.set_accept_incomplete_routing_info_during_mgmtd_bootstrapping(true);
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    info = client.getRoutingInfo();
    CO_ASSERT_TRUE(info && info->raw());
    CO_ASSERT_EQ(info->raw()->routingInfoVersion, flat::RoutingInfoVersion(5));
    CO_ASSERT_FALSE(info->raw()->getTarget(targetId)->nodeId.has_value());
  }());
}

TEST_F(MgmtdClientTest, testRetryAllAvailableAddresses) {
  Machine::visitRecords.clear();
  Machine ma(flat::NodeId(1), {ada, adb, adc});
  Machine mb(flat::NodeId(2), {add, adf});
  Machine mc(flat::NodeId(3), {adj});

  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::vector<Machine *> machines;

    explicit StubFactory(std::vector<Machine *> v)
        : machines(std::move(v)) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      for (auto *m : machines) {
        auto stub = m->createStub(addr);
        if (stub) return stub;
      }
      return nullptr;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({adj});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  config.set_network_type(net::Address::TCP);
  MgmtdClient client("", std::make_unique<StubFactory>(std::vector{&ma, &mb, &mc}), config);

  flat::RoutingInfo ri;
  ri.routingInfoVersion = flat::RoutingInfoVersion(2);
  ri.nodes[ma.selfInfo.nodeId] = flat::toNode(ma.selfInfo);
  ri.nodes[mb.selfInfo.nodeId] = flat::toNode(mb.selfInfo);
  ri.nodes[mc.selfInfo.nodeId] = flat::toNode(mc.selfInfo);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    mc.primary = &mc.selfInfo;
    mc.routingInfo = &ri;
    CO_START_CLIENT(client);

    Machine::visitRecords.clear();
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    {
      std::vector<std::pair<String, net::Address>> expected = {{"GetPrimaryMgmtd", adj}, {"GetRoutingInfo", adj}};
      CO_ASSERT_RECORDS_EQ(expected);
    }

    mc.primary = makeError(RPCCode::kConnectFailed);
    Machine::visitRecords.clear();
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), MgmtdClientCode::kPrimaryMgmtdNotFound);
    {
      std::vector<std::pair<String, net::Address>> expected = {
          {"GetRoutingInfo", adj},
          {"GetPrimaryMgmtd", ada},
          {"GetPrimaryMgmtd", adb},
          {"GetPrimaryMgmtd", adc},
          {"GetPrimaryMgmtd", add},
      };
      CO_ASSERT_RECORDS_EQ(expected);
    }
  }());
}

TEST_F(MgmtdClientTest, testRetryEndWhenNoPrimary) {
  Machine::visitRecords.clear();
  Machine ma(flat::NodeId(1), {ada, adb, adc});
  Machine mb(flat::NodeId(2), {add, adf});
  Machine mc(flat::NodeId(3), {adj});

  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::vector<Machine *> machines;

    explicit StubFactory(std::vector<Machine *> v)
        : machines(std::move(v)) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      for (auto *m : machines) {
        auto stub = m->createStub(addr);
        if (stub) return stub;
      }
      return nullptr;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({adj});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  config.set_network_type(net::Address::TCP);
  MgmtdClient client("", std::make_unique<StubFactory>(std::vector{&ma, &mb, &mc}), config);

  flat::RoutingInfo ri;
  ri.routingInfoVersion = flat::RoutingInfoVersion(2);
  ri.nodes[ma.selfInfo.nodeId] = flat::toNode(ma.selfInfo);
  ri.nodes[mb.selfInfo.nodeId] = flat::toNode(mb.selfInfo);
  ri.nodes[mc.selfInfo.nodeId] = flat::toNode(mc.selfInfo);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    mc.primary = &mc.selfInfo;
    mc.routingInfo = &ri;
    CO_START_CLIENT(client);

    Machine::visitRecords.clear();
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    {
      std::vector<std::pair<String, net::Address>> expected = {{"GetPrimaryMgmtd", adj}, {"GetRoutingInfo", adj}};
      CO_ASSERT_RECORDS_EQ(expected);
    }

    ma.primary = nullptr;
    mc.primary = makeError(RPCCode::kConnectFailed);
    Machine::visitRecords.clear();
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), MgmtdClientCode::kPrimaryMgmtdNotFound);
    {
      // After mc (primary) dies, client probes all known mgmtds:
      // - mc: adj already probed (network error) -> skip
      // - mb: add returns kConnectFailed -> skip
      // - ma: ada returns nullopt (no primary yet) -> continue (not stop early)
      // All nodes exhausted -> kPrimaryMgmtdNotFound
      std::vector<std::pair<String, net::Address>> expected = {
          {"GetRoutingInfo", adj},
          {"GetPrimaryMgmtd", add},
          {"GetPrimaryMgmtd", ada},
      };
      CO_ASSERT_RECORDS_EQ(expected);
    }
  }());
}

TEST_F(MgmtdClientTest, testRetryUnknownAddrs) {
  Machine::visitRecords.clear();
  Machine ma(flat::NodeId(1), {ada, adb, adc});
  Machine mb(flat::NodeId(2), {add, adf});
  Machine mc(flat::NodeId(3), {adj});

  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::vector<Machine *> machines;

    explicit StubFactory(std::vector<Machine *> v)
        : machines(std::move(v)) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) {
      auto addr = addrs.front();
      for (auto *m : machines) {
        auto stub = m->createStub(addr);
        if (stub) return stub;
      }
      return nullptr;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({adj, add});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  config.set_network_type(net::Address::TCP);
  MgmtdClient client("", std::make_unique<StubFactory>(std::vector{&ma, &mb, &mc}), config);

  flat::RoutingInfo ri;
  ri.routingInfoVersion = flat::RoutingInfoVersion(2);
  ri.nodes[ma.selfInfo.nodeId] = flat::toNode(ma.selfInfo);
  ri.nodes[mc.selfInfo.nodeId] = flat::toNode(mc.selfInfo);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    mc.primary = &mc.selfInfo;
    mc.routingInfo = &ri;
    CO_START_CLIENT(client);

    Machine::visitRecords.clear();
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    {
      // addrMap_ is an unordered_map, so initial bootstrap may either hit `adj` first or probe unreachable `add` before
      // `adj`.
      auto actual = convert(Machine::visitRecords);
      auto direct = convert({{"GetPrimaryMgmtd", adj}, {"GetRoutingInfo", adj}});
      auto afterAdd = convert({{"GetPrimaryMgmtd", add}, {"GetPrimaryMgmtd", adj}, {"GetRoutingInfo", adj}});
      CO_ASSERT_TRUE(actual == direct || actual == afterAdd);
    }

    mc.primary = makeError(RPCCode::kConnectFailed);
    Machine::visitRecords.clear();
    CO_ASSERT_ERROR(co_await client.refreshRoutingInfo(false), MgmtdClientCode::kPrimaryMgmtdNotFound);
    {
      std::vector<std::pair<String, net::Address>> expected = {
          {"GetRoutingInfo", adj},
          {"GetPrimaryMgmtd", ada},
          {"GetPrimaryMgmtd", adb},
          {"GetPrimaryMgmtd", adc},
          {"GetPrimaryMgmtd", add},
      };
      CO_ASSERT_RECORDS_EQ(expected);
    }
  }());
}

TEST_F(MgmtdClientTest, testSetGetConfigViaInvoke) {
  std::vector<net::Address> addresses = {ada};
  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::map<flat::NodeType, flat::ConfigInfo> configs;
    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) {
      auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
      stub->set_setConfigFunc([this](const mgmtd::SetConfigReq &req) -> Result<mgmtd::SetConfigRsp> {
            auto &info = configs[req.nodeType];
            auto cv = flat::ConfigVersion(info.configVersion + 1);
            info = flat::ConfigInfo::create(cv, req.content, req.desc);
            return mgmtd::SetConfigRsp::create(cv);
          })
          .set_getConfigFunc([this](const mgmtd::GetConfigReq &req) -> Result<mgmtd::GetConfigRsp> {
            if (configs.contains(req.nodeType)) return mgmtd::GetConfigRsp::create(configs[req.nodeType]);
            return mgmtd::GetConfigRsp::create(std::nullopt);
          })
          .set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
            return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), ada));
          });
      return stub;
    }
  };

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses(addresses);
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  MgmtdClient client("", std::make_unique<StubFactory>(), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    {
      auto res = co_await client.setConfig(flat::UserInfo{}, flat::NodeType::MGMTD, String("abcd"), "desc");
      CO_ASSERT_OK(res);
    }
    {
      auto res = co_await client.getConfig(flat::NodeType::MGMTD, flat::ConfigVersion{0});
      CO_ASSERT_OK(res);
      CO_ASSERT_TRUE(res->has_value());
      CO_ASSERT_EQ(res->value().configVersion, flat::ConfigVersion{1});
      CO_ASSERT_EQ(res->value().content, "abcd");
      CO_ASSERT_EQ(res->value().desc, "desc");

      res = co_await client.getConfig(flat::NodeType::META, flat::ConfigVersion{0});
      CO_ASSERT_OK(res);
      CO_ASSERT_TRUE(!res->has_value());
    }
  }());
}

// Keys of the removed follower routing info load balance are ignored, so configs written for
// older versions keep loading.
TEST_F(MgmtdClientTest, testRemovedRoutingInfoKeysAreIgnored) {
  for (bool isHotUpdate : {false, true}) {
    MgmtdClient::Config config;
    ASSERT_OK(config.update(std::string_view("use_serialized_routing_info = true\n"
                                             "enable_routing_info_load_balance = true"),
                            isHotUpdate));
  }
}

// close_transport_on_timeout is passed per-RPC from the config at call time, so a hot config
// update takes effect on the next RPC without touching the cached stub.
TEST_F(MgmtdClientTest, testCloseTransportOnTimeoutIsHotUpdatable) {
  // Records what a real RPC would have passed as closeTransportOnTimeout, at the moment it is sent.
  struct RecordingStub : public mgmtd::DummyMgmtdServiceStub {
    std::vector<bool> &observed;

    explicit RecordingStub(std::vector<bool> &o)
        : observed(o) {}

    CoTryTask<mgmtd::GetRoutingInfoRsp> getRoutingInfo(const mgmtd::GetRoutingInfoReq &req,
                                                       bool closeTransportOnTimeout) override {
      observed.push_back(closeTransportOnTimeout);
      co_return mgmtd::GetRoutingInfoRsp::create(nullptr);
    }
  };

  struct StubFactory : public stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    std::vector<bool> &observed;

    explicit StubFactory(std::vector<bool> &o)
        : observed(o) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) override {
      auto stub = std::make_unique<RecordingStub>(observed);
      stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
        return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(1), ada));
      });
      return stub;
    }
  };

  std::vector<bool> observed;

  MgmtdClient::Config config;
  config.set_mgmtd_server_addresses({ada});
  config.set_enable_auto_refresh(false);
  config.set_enable_auto_heartbeat(false);
  // Default keeps the transport: mgmtd RPCs are pure two-sided messages.
  ASSERT_FALSE(config.close_transport_on_timeout());
  MgmtdClient client("", std::make_unique<StubFactory>(observed), config);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(client);
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    CO_ASSERT_EQ(observed, (std::vector<bool>{false}));

    // Flip at runtime through a hot config update: the next RPC reads the fresh value at call time.
    CO_ASSERT_OK(config.update(std::string_view("close_transport_on_timeout = true"), /*isHotUpdate=*/true));
    CO_ASSERT_OK(co_await client.refreshRoutingInfo(false));
    CO_ASSERT_EQ(observed, (std::vector<bool>{false, true}));
  }());
}

// ---- Routing info from a follower mgmtd (Config::routing_info_relay_timeout) ----
// Each test names the client-side guard of the design it covers:
//   - only the auto refresh asks a follower, and only without force and with a version to send;
//   - from a follower only "no change" or a newer snapshot is accepted;
//   - anything else falls back to the primary within the same refresh, starts the cooldown and
//     leaves the believed primary alone;
//   - the follower is taken from the current snapshot;
//   - the cooldown after a failure follows what failures cost.

// Mgmtds 1..3 behind stubs that record every GetRoutingInfo they get, one line each (see plain() and
// flagged()). Mgmtd `primary` answers as the primary. The others refuse requests that do not allow a
// follower and answer the rest like the primary would, or as `follower` says.
struct RelayMgmtds {
  using Rsp = Result<mgmtd::GetRoutingInfoRsp>;

  RelayMgmtds() {
    setStatus(1, flat::NodeStatus::PRIMARY_MGMTD);
    setStatus(2, flat::NodeStatus::HEARTBEAT_CONNECTED);
    setStatus(3, flat::NodeStatus::HEARTBEAT_CONNECTED);
    routingInfo.routingInfoVersion = flat::RoutingInfoVersion(1);
  }

  static net::Address addr(uint32_t node) { return std::array{ada, adb, adc}[node - 1]; }

  // A request without allowFollower, sent with the client's default timeout.
  static String plain(uint32_t node, uint32_t version) { return fmt::format("mgmtd {} v{}", node, version); }
  // A request with allowFollower, sent with `timeout`.
  static String flagged(uint32_t node, uint32_t version, Duration timeout = 3_s) {
    return fmt::format("mgmtd {} v{} allowFollower timeout {}", node, version, timeout);
  }

  // Changes take a new version, like on a real primary.
  void setNode(uint32_t node, net::Address addr, flat::NodeType type, flat::NodeStatus status) {
    auto info = flat::toNode(makePrimary(flat::NodeId(node), addr));
    info.type = type;
    info.status = status;
    routingInfo.nodes[flat::NodeId(node)] = info;
    bump();
  }
  void setStatus(uint32_t node, flat::NodeStatus status) { setNode(node, addr(node), flat::NodeType::MGMTD, status); }
  void bump() { routingInfo.routingInfoVersion = flat::RoutingInfoVersion(routingInfo.routingInfoVersion + 1); }
  uint32_t version() const { return routingInfo.routingInfoVersion.toUnderType(); }

  Rsp snapshot(uint32_t version) const {
    auto info = std::make_shared<flat::RoutingInfo>(routingInfo);
    info->routingInfoVersion = flat::RoutingInfoVersion(version);
    return mgmtd::GetRoutingInfoRsp::create(std::move(info));
  }

  Rsp answer(uint32_t node, const mgmtd::GetRoutingInfoReq &req, std::optional<Duration> timeout) {
    auto line = fmt::format("mgmtd {} v{}", node, req.routingInfoVersion.toUnderType());
    if (req.allowFollower) line += " allowFollower";
    if (timeout) line += fmt::format(" timeout {}", *timeout);
    calls.push_back(std::move(line));
    if (node != primary) {
      if (!req.allowFollower) return makeError(MgmtdCode::kNotPrimary, fmt::format("{}", primary));
      asked = node;
      if (follower) return follower(node, req);
    } else if (primaryUnreachable) {
      return makeError(RPCCode::kTimeout, "injected");
    } else if (primaryFails) {
      // The world is broken: the fallback to the primary fails too.
      return makeError(MgmtdCode::kNotPrimary, fmt::format("{}", primary));
    }
    if (req.routingInfoVersion == routingInfo.routingInfoVersion) return mgmtd::GetRoutingInfoRsp::create(nullptr);
    if (req.routingInfoVersion > routingInfo.routingInfoVersion)
      return makeError(MgmtdCode::kInvalidRoutingInfoVersion);
    return snapshot(version());
  }

  struct Stub : mgmtd::DummyMgmtdServiceStub {
    Stub(RelayMgmtds &mgmtds, uint32_t node)
        : mgmtds(mgmtds),
          node(node) {}

    CoTryTask<mgmtd::GetRoutingInfoRsp> getRoutingInfo(const mgmtd::GetRoutingInfoReq &req, bool) override {
      co_return mgmtds.answer(node, req, std::nullopt);
    }
    CoTryTask<mgmtd::GetRoutingInfoRsp> getRoutingInfoWithTimeout(const mgmtd::GetRoutingInfoReq &req,
                                                                  Duration timeout,
                                                                  bool) override {
      co_return mgmtds.answer(node, req, timeout);
    }

    RelayMgmtds &mgmtds;
    uint32_t node;
  };

  struct StubFactory : stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
    explicit StubFactory(RelayMgmtds &mgmtds)
        : mgmtds(mgmtds) {}

    std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) override {
      uint32_t node = 1;
      while (node < 3 && addr(node) != addrs.front()) ++node;
      auto stub = std::make_unique<RelayMgmtds::Stub>(mgmtds, node);
      stub->set_getPrimaryMgmtdFunc([this](const mgmtd::GetPrimaryMgmtdReq &) {
        ++mgmtds.probes;
        return mgmtd::GetPrimaryMgmtdRsp::create(makePrimary(flat::NodeId(mgmtds.primary), addr(mgmtds.primary)));
      });
      return stub;
    }

    RelayMgmtds &mgmtds;
  };

  uint32_t primary = 1;
  flat::RoutingInfo routingInfo;
  std::function<Rsp(uint32_t node, const mgmtd::GetRoutingInfoReq &)> follower;
  bool primaryFails = false;        // the fallback to the primary fails too (a broken world)
  bool primaryUnreachable = false;  // GetRoutingInfo to the primary gets no response (a network error)
  std::vector<String> calls;
  uint32_t asked = 0;  // the follower asked last
  int probes = 0;      // GetPrimaryMgmtd requests
};

struct RelayClient {
  explicit RelayClient(Duration relayTimeout = 3_s) {
    config.set_mgmtd_server_addresses({ada});
    config.set_enable_auto_refresh(false);
    config.set_enable_auto_heartbeat(false);
    config.set_enable_auto_extend_client_session(false);
    config.set_routing_info_relay_timeout(relayTimeout);
    client = std::make_unique<MgmtdClient>("", std::make_unique<RelayMgmtds::StubFactory>(mgmtds), config);
  }

  uint32_t held() const {
    auto ri = client->getRoutingInfo();
    return ri && ri->raw() ? ri->raw()->routingInfoVersion.toUnderType() : 0;
  }

  // Samples of a counter or distribution of the client, by instance (and "/tag" when the sample has
  // a non-empty tag), summed since the process started.
  static std::map<String, int64_t> metric(std::string_view name) {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    std::map<String, int64_t> counts;
    for (const auto &sample : samples) {
      if (std::string_view(sample.name) != name) continue;
      String key;
      if (auto it = sample.tags.find("instance"); it != sample.tags.end()) key = it->second;
      if (auto it = sample.tags.find("tag"); it != sample.tags.end() && !it->second.empty()) key += "/" + it->second;
      if (sample.isNumber()) {
        counts[key] += sample.number();
      } else if (sample.isDistribution()) {
        counts[key] += static_cast<int64_t>(sample.dist().cnt);
      }
    }
    return counts;
  }
  // MgmtdClient.RoutingInfoRelay since the last call, by instance.
  static std::map<String, int64_t> relayCounts() {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    std::map<String, int64_t> counts;
    for (const auto &sample : samples) {
      if (sample.name != "MgmtdClient.RoutingInfoRelay" || !sample.isNumber()) continue;
      if (auto it = sample.tags.find("instance"); it != sample.tags.end()) counts[it->second] += sample.number();
    }
    return counts;
  }

  RelayMgmtds mgmtds;
  MgmtdClient::Config config;
  std::unique_ptr<MgmtdClient> client;
};

// Runs one refresh of RelayClient `r` and checks which GetRoutingInfo requests it sent, in order (the
// expected requests are evaluated before the refresh), and that it left the client up to date.
#define CO_ASSERT_REFRESH_SENDS(refresh, ...)   \
  do {                                          \
    std::vector<String> _expected{__VA_ARGS__}; \
    r.mgmtds.calls.clear();                     \
    CO_ASSERT_OK(co_await (refresh));           \
    CO_ASSERT_EQ(r.mgmtds.calls, _expected);    \
    CO_ASSERT_EQ(r.held(), r.mgmtds.version()); \
  } while (false)

// OffEquiv: with routing_info_relay_timeout = 0 (the default) every refresh asks the primary, with
// the request it sent before.
TEST_F(MgmtdClientTest, testRoutingInfoRelayOffAsksOnlyThePrimary) {
  ASSERT_EQ(MgmtdClient::Config().routing_info_relay_timeout(), 0_s);
  RelayClient r(0_s);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    RelayClient::relayCounts();
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 1));
    r.mgmtds.bump();
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 1));
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(false), RelayMgmtds::plain(1, 2));
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(true), RelayMgmtds::plain(1, 0));
    CO_ASSERT_EQ(r.mgmtds.probes, 1);
    CO_ASSERT_TRUE(RelayClient::relayCounts().empty());
  }());
}

// With the relay on, the auto refresh asks a follower first, allowing it to answer and sending
// the version held, with the relay timeout. A refresh for any other reason, a forced one and the
// first one (no version to send) ask the primary as before. An answer from the follower ("no
// change" or a newer snapshot) completes the refresh without asking the primary.
TEST_F(MgmtdClientTest, testRoutingInfoRelayOnlyForAutoRefresh) {
  RelayClient r;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    RelayClient::relayCounts();
    // Nothing held yet: the primary.
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    // "No change" from the follower.
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    auto f = r.mgmtds.asked;
    CO_ASSERT_TRUE(f == 2 || f == 3);
    CO_ASSERT_EQ(r.mgmtds.calls, (std::vector<String>{RelayMgmtds::flagged(f, 1)}));

    // Other refreshes do not go to a follower.
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(false, "storage_client_retry"), RelayMgmtds::plain(1, 1));
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(false), RelayMgmtds::plain(1, 1));
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(true), RelayMgmtds::plain(1, 0));
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(true, "auto_refresh"), RelayMgmtds::plain(1, 0));

    // A newer snapshot from the same follower.
    r.mgmtds.bump();
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(f, 1));
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(f, 2));

    // Hot updates apply to the next refresh.
    CO_ASSERT_OK(r.config.update(std::string_view("routing_info_relay_timeout = '0s'"), /*isHotUpdate=*/true));
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 2));
    CO_ASSERT_OK(r.config.update(std::string_view("routing_info_relay_timeout = '5s'"), /*isHotUpdate=*/true));
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(f, 2, 5_s));
    CO_ASSERT_FALSE(r.config.update(std::string_view("routing_info_relay_timeout = '-1s'"), /*isHotUpdate=*/true));

    CO_ASSERT_EQ(r.mgmtds.probes, 1);
    CO_ASSERT_EQ(RelayClient::relayCounts(), (std::map<String, int64_t>{{"null", 3}, {"snapshot", 1}}));
  }());
}

// When the follower refuses, fails, times out, or sends a snapshot that is
// not newer than the one held (which the client would otherwise take as a fatal version rollback),
// the same refresh asks the primary and succeeds. The follower's answer is not interpreted: no
// retry, no probing, and the primary stays the one the client believed in, even when the follower
// names another node.
TEST_F(MgmtdClientTest, testRoutingInfoRelayFallsBackToPrimary) {
  RelayClient r;
  r.client->setRoutingInfoRelayCooldownForTest(0_s);  // ask a follower again right away
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    RelayClient::relayCounts();
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    using Answer = std::function<RelayMgmtds::Rsp(uint32_t node, uint32_t version)>;
    std::vector<Answer> answers = {
        [](uint32_t node, uint32_t) { return makeError(MgmtdCode::kNotPrimary, node == 2 ? "3" : "2"); },
        [](uint32_t, uint32_t) { return makeError(MgmtdCode::kNotPrimary); },
        [](uint32_t, uint32_t) { return makeError(MgmtdCode::kInvalidRoutingInfoVersion); },
        [](uint32_t, uint32_t) { return makeError(RPCCode::kRequestRefused); },
        [](uint32_t, uint32_t) { return makeError(RPCCode::kTimeout); },
    };
    for (bool primaryMoved : {false, true}) {
      for (auto &answer : answers) {
        r.mgmtds.follower = [&](uint32_t node, const mgmtd::GetRoutingInfoReq &req) {
          return answer(node, req.routingInfoVersion.toUnderType());
        };
        auto held = r.held();
        if (primaryMoved) r.mgmtds.bump();
        r.mgmtds.calls.clear();
        CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
        CO_ASSERT_EQ(r.mgmtds.calls,
                     (std::vector<String>{RelayMgmtds::flagged(r.mgmtds.asked, held), RelayMgmtds::plain(1, held)}));
        CO_ASSERT_EQ(r.held(), r.mgmtds.version());
      }
    }
    // A snapshot that is not newer is a bug in that follower, not a cost: the client leaves followers
    // alone for 5 minutes, which the test hook does not shorten. So this is checked once, last.
    {
      r.mgmtds.follower = [&](uint32_t, const mgmtd::GetRoutingInfoReq &req) {
        return r.mgmtds.snapshot(req.routingInfoVersion.toUnderType());
      };
      auto held = r.held();
      r.mgmtds.calls.clear();
      CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
      CO_ASSERT_EQ(r.mgmtds.calls,
                   (std::vector<String>{RelayMgmtds::flagged(r.mgmtds.asked, held), RelayMgmtds::plain(1, held)}));
      CO_ASSERT_EQ(r.held(), r.mgmtds.version());
      // Inside the cooldown the next refresh asks only the primary.
      auto heldNow = r.held();
      r.mgmtds.calls.clear();
      CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
      CO_ASSERT_EQ(r.mgmtds.calls, (std::vector<String>{RelayMgmtds::plain(1, heldNow)}));
    }
    CO_ASSERT_EQ(r.mgmtds.probes, 1);
    CO_ASSERT_EQ(RelayClient::relayCounts(),
                 (std::map<String, int64_t>{{"error", 8}, {"timeout", 2}, {"not_newer", 1}}));
  }());
}

// The cooldown values are pure functions of what the failure cost, so they are tested directly:
// a quick failure waits one auto refresh interval, a slow one 30 times what it took, a failure that
// is not a broken world never waits longer than the relay timeout, a follower answering a snapshot
// that is not newer waits the longest, and every value is jittered by +-20%.
TEST(MgmtdClientCooldownTest, testRelayCooldownTiers) {
  using namespace detail;
  constexpr auto kAutoRefresh = 10_s;
  constexpr auto kRelayTimeout = 22_s;
  auto cap = relayCooldownCap(kAutoRefresh, kRelayTimeout);
  ASSERT_EQ(cap, kRelayTimeout);
  // 30 * 100ms is below an auto refresh interval; 30 * 2s and up are above the cap.
  ASSERT_EQ(relayCostCooldown(100_ms, kAutoRefresh, cap, 0.0), kAutoRefresh);
  ASSERT_EQ(relayCostCooldown(2_s, kAutoRefresh, cap, 0.0), cap);
  ASSERT_EQ(relayCostCooldown(10_s, kAutoRefresh, cap, 0.0), cap);
  ASSERT_EQ(relayCostCooldown(20_s, kAutoRefresh, cap, 0.0), cap);
  ASSERT_EQ(relayShortCooldown(kAutoRefresh, 0.0), kAutoRefresh);
  ASSERT_EQ(relayNotNewerCooldown(), 5_min);
  // The cap follows the relay timeout, and never goes below an auto refresh interval.
  ASSERT_EQ(relayCooldownCap(kAutoRefresh, 60_s), 60_s);
  ASSERT_EQ(relayCooldownCap(kAutoRefresh, 3_s), kAutoRefresh);
  // Jitter: within +-20% and not the same value for all clients.
  std::set<int64_t> values;
  for (int i = 0; i < 1000; ++i) {
    auto value = relayCostCooldown(2_s, kAutoRefresh, cap, 0.2);
    ASSERT_GE(value, Duration(kRelayTimeout * 0.8));
    ASSERT_LE(value, Duration(kRelayTimeout * 1.2));
    values.insert(value.count());
  }
  ASSERT_GE(values.size(), 2);
}

// A quick refusal costs one auto refresh interval (short/cheap), and no follower is asked
// inside the cooldown; a slow refusal costs its own cost capped at the relay timeout (capped); a
// follower answering a snapshot that is not newer is left alone for 5 minutes.
TEST_F(MgmtdClientTest, testRoutingInfoRelayCooldown) {
  RelayClient r;
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  // One auto refresh interval here, so the test does not wait 10s to leave a cooldown.
  r.client->setRoutingInfoRelayCooldownForTest(30_ms, 100_ms);
  auto refuse = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
    return makeError(MgmtdCode::kNotPrimary, "1");
  };
  auto refuseSlowly = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return makeError(MgmtdCode::kNotPrimary, "1");
  };
  auto notNewer = [&](uint32_t, const mgmtd::GetRoutingInfoReq &req) {
    return r.mgmtds.snapshot(req.routingInfoVersion.toUnderType());
  };
  auto cooldowns = []() { return RelayClient::metric("MgmtdClient.RoutingInfoRelayCooldown"); };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    // Runs one auto refresh and returns whether it asked a follower first.
    auto askedFollower = [&]() -> CoTask<bool> {
      r.mgmtds.calls.clear();
      auto res = co_await r.client->autoRefreshRoutingInfoForTest();
      EXPECT_TRUE(res.hasValue());
      EXPECT_EQ(r.held(), r.mgmtds.version());
      co_return !r.mgmtds.calls.empty() && r.mgmtds.calls.front().find("allowFollower") != String::npos;
    };

    // A quick refusal: one auto refresh interval (30ms here), and no follower while it lasts.
    cooldowns();  // reset
    r.mgmtds.follower = refuse;
    CO_ASSERT_TRUE(co_await askedFollower());
    CO_ASSERT_FALSE(co_await askedFollower());
    CO_ASSERT_EQ(cooldowns(), (std::map<String, int64_t>{{"short/cheap", 1}}));
    co_await folly::coro::sleep(std::chrono::milliseconds(60));

    // A slow refusal: capped at the cap (100ms here), so after 150ms a follower is asked again.
    r.mgmtds.follower = refuseSlowly;
    cooldowns();  // reset
    CO_ASSERT_TRUE(co_await askedFollower());
    CO_ASSERT_FALSE(co_await askedFollower());
    co_await folly::coro::sleep(std::chrono::milliseconds(150));
    CO_ASSERT_TRUE(co_await askedFollower());
    CO_ASSERT_EQ(cooldowns(), (std::map<String, int64_t>{{"capped", 2}}));
    co_await folly::coro::sleep(std::chrono::milliseconds(150));  // the last attempt capped too

    // A snapshot that is not newer: the longest cooldown, whatever the attempt cost.
    r.mgmtds.follower = notNewer;
    cooldowns();  // reset
    CO_ASSERT_TRUE(co_await askedFollower());
    CO_ASSERT_FALSE(co_await askedFollower());
    CO_ASSERT_EQ(cooldowns(), (std::map<String, int64_t>{{"not_newer", 1}}));
  }());
}

// A failure drops the chosen follower, so the next attempt picks again instead of
// sticking to the one that just failed. With two eligible followers a sticky choice would ask the
// same one every time.
TEST_F(MgmtdClientTest, testFollowerChoiceIsNotStickyAfterAFailure) {
  RelayClient r;
  r.client->setRoutingInfoRelayCooldownForTest(0_s);  // a follower again right away
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  std::set<String> askedNodes;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
    r.mgmtds.follower = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
      return makeError(MgmtdCode::kNotPrimary, "1");
    };
    for (int i = 0; i < 20; ++i) {
      r.mgmtds.calls.clear();
      CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
      CO_ASSERT_EQ(r.mgmtds.calls.size(), 2u);
      askedNodes.insert(r.mgmtds.calls.front());
    }
  }());
  ASSERT_GE(askedNodes.size(), 2u);
}

// A failure whose fallback to the primary also fails is a broken world: it waits one auto
// refresh interval, not the cost of the attempt. The same slow attempt with a healthy primary waits
// its cost instead.
TEST_F(MgmtdClientTest, testWorldBrokenCooldownIsShort) {
  RelayClient r;
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  r.client->setRoutingInfoRelayCooldownForTest(100_ms, 1_s);
  auto refuseSlowly = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return makeError(MgmtdCode::kNotPrimary, "1");
  };
  auto cooldowns = []() { return RelayClient::metric("MgmtdClient.RoutingInfoRelayCooldown"); };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    // Broken world: the follower leg and the fallback to the primary both fail.
    r.mgmtds.follower = refuseSlowly;
    r.mgmtds.primaryFails = true;
    cooldowns();  // reset
    r.mgmtds.calls.clear();
    auto res = co_await r.client->autoRefreshRoutingInfoForTest();
    CO_ASSERT_FALSE(res.hasValue());
    CO_ASSERT_GE(r.mgmtds.calls.size(), 2u);
    CO_ASSERT_NE(r.mgmtds.calls.front().find("allowFollower"), String::npos);
    CO_ASSERT_EQ(cooldowns(), (std::map<String, int64_t>{{"short/world_broken", 1}}));

    // The same slow attempt with a healthy primary waits its cost (capped), not one interval.
    r.mgmtds.primaryFails = false;
    co_await folly::coro::sleep(std::chrono::milliseconds(150));
    cooldowns();  // reset
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(cooldowns(), (std::map<String, int64_t>{{"capped", 1}}));
  }());
}

// The cooldown is anchored at the end of the attempt, not at its start: an attempt that takes
// longer than the cooldown must not have its cooldown already expired when it ends.
TEST_F(MgmtdClientTest, testCooldownIsAnchoredAtObservation) {
  RelayClient r;
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  r.client->setRoutingInfoRelayCooldownForTest(100_ms);  // short and cap are both 100ms
  auto refuseSlowly = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return makeError(MgmtdCode::kNotPrimary, "1");
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    r.mgmtds.follower = refuseSlowly;
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    r.mgmtds.follower = nullptr;
    // The attempt took 300ms, longer than the 100ms cooldown. Anchored at its start, the cooldown
    // would be over by now and a follower would be asked; anchored at its end, it is not.
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 1u);
    CO_ASSERT_EQ(r.mgmtds.calls.front().find("allowFollower"), String::npos);
    co_await folly::coro::sleep(std::chrono::milliseconds(150));
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 1u);
    CO_ASSERT_NE(r.mgmtds.calls.front().find("allowFollower"), String::npos);
  }());
}

// A change of the believed primary clears the cooldown, so a client that took a cooldown in
// the old world asks a follower again as soon as the new primary answers.
TEST_F(MgmtdClientTest, testCooldownClearedOnPrimaryChange) {
  RelayClient r;
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  r.client->setRoutingInfoRelayCooldownForTest(1_s, 5_min);
  auto refuse = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
    return makeError(MgmtdCode::kNotPrimary, "1");
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    // A failing follower starts a 1s cooldown.
    r.mgmtds.follower = refuse;
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 2u);

    // The primary moves to mgmtd 2; the fallback learns it and succeeds, which clears the cooldown.
    RelayClient::metric("MgmtdClient.RoutingInfoRelayCooldownReset");  // reset
    r.mgmtds.primary = 2;
    r.mgmtds.follower = nullptr;
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 2u);
    CO_ASSERT_EQ(RelayClient::metric("MgmtdClient.RoutingInfoRelayCooldownReset"),
                 (std::map<String, int64_t>{{"primary_changed", 1}}));
    CO_ASSERT_EQ(r.held(), r.mgmtds.version());

    // No longer in the cooldown: the very next refresh asks a follower first, and its answer
    // completes the refresh.
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 1u);
    CO_ASSERT_NE(r.mgmtds.calls.front().find("allowFollower"), String::npos);
  }());
}

// Losing the primary and finding the same one again is not a change of world. The cooldown
// stays, and with it what it was taken for (a follower that is slow or broken does not get better
// because the primary did not respond once).
TEST_F(MgmtdClientTest, testCooldownKeptWhenTheSamePrimaryIsFoundAgain) {
  RelayClient r;
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  r.client->setRoutingInfoRelayCooldownForTest(5_min);
  auto resets = []() { return RelayClient::metric("MgmtdClient.RoutingInfoRelayCooldownReset"); };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    // A refusing follower starts the cooldown.
    r.mgmtds.follower = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
      return makeError(MgmtdCode::kNotPrimary, "1");
    };
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 2u);
    r.mgmtds.follower = nullptr;

    // The primary does not respond and no mgmtd names another one: the client gives it up ...
    resets();  // reset
    auto probes = r.mgmtds.probes;
    r.mgmtds.primaryUnreachable = true;
    auto res = co_await r.client->autoRefreshRoutingInfoForTest();
    CO_ASSERT_FALSE(res.hasValue());
    // ... and probes its way back to the same one once it responds.
    r.mgmtds.primaryUnreachable = false;
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, r.held()));
    CO_ASSERT_GE(r.mgmtds.probes, probes + 1);

    // Still in the cooldown: no follower is asked.
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, r.held()));
    CO_ASSERT_TRUE(resets().empty());
  }());
}

// The primary that issued the held snapshot is PRIMARY_MGMTD in it, so it is never asked as a
// follower, also not after another mgmtd took over (it may be dead) while the client still holds
// that snapshot: with mgmtd 2 the believed primary, only mgmtd 3 is left to ask.
TEST_F(MgmtdClientTest, testPrimaryOfTheSnapshotIsNotAskedAsFollower) {
  RelayClient r;
  r.client->setRoutingInfoRelayCooldownForTest(0_s);  // a follower again right away
  r.client->setRoutingInfoRelayJitterForTest(0.0);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));

    // Mgmtd 2 takes over. The client learns it from a refresh that goes to the primary, and keeps
    // the snapshot of mgmtd 1: nothing newer is published.
    r.mgmtds.primary = 2;
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(false),
                            RelayMgmtds::plain(1, r.held()),
                            RelayMgmtds::plain(2, r.held()));
    // Every attempt fails, so every attempt picks again.
    r.mgmtds.follower = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
      return makeError(MgmtdCode::kNotPrimary, "2");
    };
    for (int i = 0; i < 20; ++i) {
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(),
                              RelayMgmtds::flagged(3, r.held()),
                              RelayMgmtds::plain(2, r.held()));
    }
  }());
}

// Every reason not to ask a follower is counted, including "disabled", which is what
// shows that a host has the binary with the follower path even while the path is off.
TEST_F(MgmtdClientTest, testSkipReasons) {
  auto skips = []() { return RelayClient::metric("MgmtdClient.RoutingInfoRelaySkip"); };
  // disabled: with the relay timeout 0 (the default) no follower is ever asked.
  {
    RelayClient r(0_s);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_START_CLIENT(*r.client);
      skips();  // reset
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
      CO_ASSERT_EQ(skips(), (std::map<String, int64_t>{{"disabled", 1}}));
    }());
  }
  // no_snapshot: nothing is held yet, so there is no version to send; no_candidate: no connected
  // follower mgmtd in the snapshot.
  {
    RelayClient r;
    r.mgmtds.setStatus(2, flat::NodeStatus::HEARTBEAT_FAILED);
    r.mgmtds.setStatus(3, flat::NodeStatus::HEARTBEAT_FAILED);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_START_CLIENT(*r.client);
      skips();  // reset
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
      CO_ASSERT_EQ(skips(), (std::map<String, int64_t>{{"no_snapshot", 1}}));
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, r.held()));
      CO_ASSERT_EQ(skips(), (std::map<String, int64_t>{{"no_candidate", 1}}));
    }());
  }
  // cooldown: a failed attempt, then another refresh inside the cooldown.
  {
    RelayClient r;
    r.client->setRoutingInfoRelayCooldownForTest(5_min);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      CO_START_CLIENT(*r.client);
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
      r.mgmtds.follower = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
        return makeError(MgmtdCode::kNotPrimary, "1");
      };
      r.mgmtds.calls.clear();
      CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
      r.mgmtds.follower = nullptr;
      skips();  // reset
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, r.held()));
      CO_ASSERT_EQ(skips(), (std::map<String, int64_t>{{"cooldown", 1}}));
    }());
  }
}

// The follower leg reports its own latency, so a slow failure (about the relay timeout) can be
// told from a quick refusal.
TEST_F(MgmtdClientTest, testFollowerLegLatency) {
  RelayClient r;
  auto latency = []() { return RelayClient::metric("MgmtdClient.RoutingInfoRelayLatency"); };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
    // An accepted leg.
    latency();  // reset
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 1u);
    CO_ASSERT_EQ(latency(), (std::map<String, int64_t>{{"null", 1}}));
    // A failed one.
    r.mgmtds.follower = [](uint32_t, const mgmtd::GetRoutingInfoReq &) -> RelayMgmtds::Rsp {
      return makeError(RPCCode::kTimeout);
    };
    latency();  // reset
    r.mgmtds.calls.clear();
    CO_ASSERT_OK(co_await r.client->autoRefreshRoutingInfoForTest());
    CO_ASSERT_EQ(r.mgmtds.calls.size(), 2u);
    CO_ASSERT_EQ(latency(), (std::map<String, int64_t>{{"timeout", 1}}));
  }());
}

// The follower asked is a mgmtd that the current snapshot shows as HEARTBEAT_CONNECTED and that
// is not the believed primary; the choice sticks while it stays eligible. Without one the primary
// is asked.
TEST_F(MgmtdClientTest, testRoutingInfoRelayAsksAConnectedFollower) {
  RelayClient r;
  auto &m = r.mgmtds;
  // Not eligible: mgmtds that are down, disabled or not heard of yet, and nodes that are not mgmtds.
  m.setStatus(2, flat::NodeStatus::HEARTBEAT_FAILED);
  m.setStatus(3, flat::NodeStatus::DISABLED);
  m.setNode(9, add, flat::NodeType::STORAGE, flat::NodeStatus::HEARTBEAT_CONNECTED);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_START_CLIENT(*r.client);
    RelayClient::relayCounts();
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, 0));
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, m.version()));
    m.setStatus(2, flat::NodeStatus::HEARTBEAT_CONNECTING);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, r.held()));
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, m.version()));

    // Mgmtd 3 comes up; the snapshot showing it is fetched from the primary.
    m.setStatus(3, flat::NodeStatus::HEARTBEAT_CONNECTED);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(1, r.held()));
    for (int i = 0; i < 3; ++i) {
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(3, m.version()));
    }
    // Mgmtd 2 comes up too: mgmtd 3 stays the one asked.
    m.setStatus(2, flat::NodeStatus::HEARTBEAT_CONNECTED);
    for (int i = 0; i < 8; ++i) {
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(3, r.held()));
    }
    // Mgmtd 3 goes down: once the client has the snapshot showing it, it asks mgmtd 2.
    m.setStatus(3, flat::NodeStatus::HEARTBEAT_FAILED);
    CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(3, r.held()));
    for (int i = 0; i < 3; ++i) {
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::flagged(2, m.version()));
    }

    // Mgmtd 2 becomes primary and the client learns it, while its snapshot still shows mgmtd 2 as a
    // connected follower: nobody is left to ask.
    m.primary = 2;
    CO_ASSERT_REFRESH_SENDS(r.client->refreshRoutingInfo(false),
                            RelayMgmtds::plain(1, m.version()),
                            RelayMgmtds::plain(2, m.version()));
    for (int i = 0; i < 3; ++i) {
      CO_ASSERT_REFRESH_SENDS(r.client->autoRefreshRoutingInfoForTest(), RelayMgmtds::plain(2, m.version()));
    }
    // No attempt failed along the way.
    auto counts = RelayClient::relayCounts();
    CO_ASSERT_EQ(counts.size(), 2);
    CO_ASSERT_EQ(counts["null"] + counts["snapshot"], 15);
  }());
}

}  // namespace
}  // namespace hf3fs::client::tests
