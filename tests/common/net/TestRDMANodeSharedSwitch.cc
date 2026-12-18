#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/net/Client.h"
#include "common/net/NodeSharedConcurrency.h"
#include "common/net/RDMAControl.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

class TestRDMANodeSharedSwitch : public SetupIB {
 protected:
  Path directory() const { return Path(temp_.path().string()) / "state"; }

  static auto acquire(RDMAControlImpl &control) {
    const auto &device = IBDevice::all().front();
    return folly::coro::blockingWait(control.acquireRead(device->id(), device->ports().begin()->first, 1, 30_ms));
  }

 private:
  folly::test::TemporaryDirectory temp_;
};

TEST_F(TestRDMANodeSharedSwitch, EnabledInitializationFailureRejectsClientStart) {
  FdWrapper blocker(::creat(directory().c_str(), 0600));
  ASSERT_TRUE(blocker.valid());
  Client::Config config;
  config.rdma_control().set_node_shared_directory(directory());
  config.rdma_control().set_enable_node_shared(true);
  Client client(config);
  ASSERT_ERROR(client.start(), StatusCode::kIOError);
}

TEST_F(TestRDMANodeSharedSwitch, InvalidHotPolicyRequiresMembershipBeforeFirstSharedRead) {
  RDMAControlConfig config;
  config.set_node_shared_directory(directory());
  RDMAControlImpl control(config);
  ASSERT_OK(control.start());

  ASSERT_OK(config.update(toml::table{{"enable_node_shared", true}, {"max_rdma_write_bandwidth_ratio", -1.0}}));
  ASSERT_ERROR(acquire(control), StatusCode::kInvalidConfig);
  ASSERT_OK(config.update(toml::table{{"max_rdma_write_bandwidth_ratio", 0.8}}));
  ASSERT_OK(acquire(control));
  // A rejected update on a port that already holds membership keeps the published policy usable.
  ASSERT_OK(config.update(toml::table{{"max_rdma_write_bandwidth_ratio", -1.0}}));
  ASSERT_OK(acquire(control));
}

TEST_F(TestRDMANodeSharedSwitch, DisabledInitializationFailureStaysLocalAfterDirectoryRepair) {
  FdWrapper blocker(::creat(directory().c_str(), 0600));
  ASSERT_TRUE(blocker.valid());
  RDMAControlConfig config;
  config.set_node_shared_directory(directory());
  config.set_max_concurrent_transmission(1);
  ASSERT_FALSE(config.enable_node_shared());
  RDMAControlImpl control(config);
  ASSERT_OK(control.start());
  auto first = acquire(control);
  ASSERT_OK(first);

  ASSERT_EQ(0, ::unlink(directory().c_str()));
  ASSERT_EQ(0, ::mkdir(directory().c_str(), 0700));
  auto peer = NodeSharedConcurrency::open(directory());
  ASSERT_OK(peer);
  ASSERT_RESULT_EQ(true, (*peer)->tryAcquire(1));
  ASSERT_OK(config.update(toml::table{{"enable_node_shared", true}}));
  ASSERT_ERROR(acquire(control), RPCCode::kRequestExpired);
  *first = {};
  ASSERT_OK(acquire(control));
  ASSERT_OK((*peer)->release());
}

TEST_F(TestRDMANodeSharedSwitch, OutstandingGuardsReleaseTheirOriginalSlotsAcrossSwitches) {
  RDMAControlConfig config;
  config.set_node_shared_directory(directory());
  config.set_max_concurrent_transmission(1);
  ASSERT_FALSE(config.enable_node_shared());
  RDMAControlImpl control(config);
  ASSERT_OK(control.start());
  ASSERT_EQ(0, ::access((directory() / "hf3fs_rdma_concurrency_v1").c_str(), F_OK));
  auto peer = NodeSharedConcurrency::open(directory());
  ASSERT_OK(peer);
  auto firstLocal = acquire(control);
  ASSERT_OK(firstLocal);
  ASSERT_RESULT_EQ(true, (*peer)->tryAcquire(1));

  ASSERT_OK(config.update(toml::table{{"enable_node_shared", true}}));
  ASSERT_ERROR(acquire(control), RPCCode::kRequestExpired);
  ASSERT_OK((*peer)->release());
  auto shared = acquire(control);
  ASSERT_OK(shared);
  *firstLocal = {};
  ASSERT_RESULT_EQ(false, (*peer)->tryAcquire(1));

  ASSERT_OK(config.update(toml::table{{"enable_node_shared", false}}));
  auto secondLocal = acquire(control);
  ASSERT_OK(secondLocal);
  *shared = {};
  ASSERT_RESULT_EQ(true, (*peer)->tryAcquire(1));
  ASSERT_ERROR(acquire(control), RPCCode::kRequestExpired);
  *secondLocal = {};
  ASSERT_OK(acquire(control));
  ASSERT_OK((*peer)->release());
}

TEST_F(TestRDMANodeSharedSwitch, QueuedRequestUsesUpdatedThresholdInItsOriginalBackend) {
  RDMAControlConfig config;
  config.set_node_shared_directory(directory());
  config.set_max_concurrent_transmission(1);
  config.set_enable_node_shared(true);
  auto limiter = std::make_shared<RDMATransmissionLimiter>(config);
  const auto guard = config.addCallbackGuard([&] { limiter->updateConfig(); });
  ASSERT_OK(limiter->start());
  auto peer = NodeSharedConcurrency::open(directory());
  ASSERT_OK(peer);
  ASSERT_RESULT_EQ(true, (*peer)->tryAcquire(1));

  size_t checks = 0;
  // A zero-byte request checks the pending predicate once per concurrency attempt.
  auto pending = [&] {
    if (++checks == 2) {
      auto update = config.update(toml::table{{"enable_node_shared", false}, {"max_concurrent_transmission", 2}});
      EXPECT_TRUE(update);
      return bool(update);
    }
    return true;
  };
  auto waiting = folly::coro::blockingWait(limiter->acquire(UINT8_MAX, 0, 0, 1_s, pending));
  ASSERT_OK(waiting);
  ASSERT_GE(checks, 2u);
  ASSERT_RESULT_EQ(false, (*peer)->tryAcquire(2));
  auto next = folly::coro::blockingWait(limiter->acquire(UINT8_MAX, 0, 0, 30_ms));
  ASSERT_OK(next);
  ASSERT_FALSE(next->nodeShared());
  *waiting = {};
  ASSERT_RESULT_EQ(true, (*peer)->tryAcquire(2));
  ASSERT_OK((*peer)->release());
  ASSERT_OK((*peer)->release());
}

TEST_F(TestRDMANodeSharedSwitch, ClientHotUpdatesReverseAdmissionFlag) {
  Client::Config config;
  config.rdma_control().set_node_shared_directory(directory());
  Client client(config);
  ASSERT_OK(client.start());
  ASSERT_FALSE(client.options()->enableRDMAControl);

  ASSERT_OK(config.update(toml::table{{"rdma_control", toml::table{{"enable_node_shared", true}}}}));
  ASSERT_TRUE(client.options()->enableRDMAControl);
  ASSERT_OK(config.rdma_control().update(toml::table{{"enable_node_shared", false}}));
  ASSERT_FALSE(client.options()->enableRDMAControl);

  ASSERT_OK(config.update(toml::table{{"enable_rdma_control", true}}));
  ASSERT_TRUE(client.options()->enableRDMAControl);
  ASSERT_OK(config.rdma_control().update(toml::table{{"enable_node_shared", true}}));
  ASSERT_OK(config.update(toml::table{{"enable_rdma_control", false}}));
  ASSERT_TRUE(client.options()->enableRDMAControl);
}

TEST_F(TestRDMANodeSharedSwitch, ClientReverseAdmissionAfterInitializationFailure) {
  FdWrapper blocker(::creat(directory().c_str(), 0600));
  ASSERT_TRUE(blocker.valid());
  Client::Config config;
  config.rdma_control().set_node_shared_directory(directory());
  Client client(config);
  ASSERT_OK(client.start());
  ASSERT_FALSE(client.options()->enableRDMAControl);

  ASSERT_EQ(0, ::unlink(directory().c_str()));
  ASSERT_OK(config.rdma_control().update(toml::table{{"enable_node_shared", true}}));
  ASSERT_FALSE(client.options()->enableRDMAControl);
  ASSERT_OK(config.update(toml::table{{"enable_rdma_control", true}}));
  ASSERT_TRUE(client.options()->enableRDMAControl);
}

}  // namespace
}  // namespace hf3fs::net::test
