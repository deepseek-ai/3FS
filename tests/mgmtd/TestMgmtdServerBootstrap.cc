#include <folly/experimental/coro/BlockingWait.h>

#include "MgmtdTestHelper.h"
#include "common/kv/mem/MemKVEngine.h"
#include "mgmtd/MgmtdServer.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {

/// MemKVEngine that delays every transaction creation, simulating slow FDB, so
/// the first lease-extend round cannot finish before MgmtdServer::start would
/// return without waiting for it.
class SlowKVEngine : public kv::IKVEngine {
 public:
  explicit SlowKVEngine(std::chrono::milliseconds delay)
      : delay_(delay) {}

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return createReadWriteTransaction();
  }

  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    std::this_thread::sleep_for(delay_);
    return engine_.createReadWriteTransaction();
  }

 private:
  std::chrono::milliseconds delay_;
  kv::MemKVEngine engine_;
};

TEST(MgmtdServerBootstrapTest, testHoldsLeaseBeforeAcceptingRequests) {
  MgmtdServer::Config config;
  auto &baseConfig = config.base();
  for (size_t i = 0; i < baseConfig.groups_length(); ++i) {
    baseConfig.groups(i).set_network_type(net::Address::LOCAL);
    baseConfig.groups(i).listener().set_listen_port(0);
    baseConfig.groups(i).listener().set_reuse_port(true);
  }

  auto server = std::make_unique<MgmtdServer>(config);
  ASSERT_OK(server->setup());

  flat::AppInfo appInfo;
  appInfo.nodeId = flat::NodeId(1);
  appInfo.clusterId = "clusterId";
  appInfo.hostname = "hostname";
  appInfo.pid = 1;
  for (auto &group : server->groups()) {
    appInfo.serviceGroups.emplace_back(group->serviceNameList(), group->addressList());
  }

  // start() must wait for the first lease-extend round: right after it
  // returns, the server already holds the lease and can serve as primary
  // instead of answering NotPrimary until the round completes.
  ASSERT_OK(server->start(appInfo, std::make_shared<SlowKVEngine>(std::chrono::milliseconds(300))));

  MgmtdTestHelper helper(*server);
  auto &state = helper.getState();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto lease = co_await state.currentLease(state.utcNow());
    CO_ASSERT_TRUE(lease.has_value());
    CO_ASSERT_EQ(lease->primary.nodeId, appInfo.nodeId);
  }());

  server->stopAndJoin();
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
