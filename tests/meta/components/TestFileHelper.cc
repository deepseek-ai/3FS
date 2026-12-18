#include <chrono>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/Math.h>
#include <folly/Portability.h>
#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest-param-test.h>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientInMem.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "gtest/gtest.h"
#include "meta/components/GcManager.h"
#include "meta/components/GcQueues.h"
#include "meta/components/SessionManager.h"
#include "meta/store/Inode.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

class TestFileHelperStatFs : public MetaTestBase<mem::MemKV> {
 protected:
  using Type = GcQueueType;

  void SetUp() override {
    MetaTestBase::SetUp();
    config_.set_num_meta(1);
    config_.mock_meta().gc().set_enable(false);
    config_.mock_meta().balanced_chain_allocator().set_enable(false);
    cluster_.reset(new MockCluster(createMockCluster(config_)));
    helper_ = &cluster_->meta().getFileHelper();
    helper_->stopAndJoin();  // Each case drives sampling explicitly.
    // Discard any sample collected during cluster startup.
    {
      auto cached = helper_->cachedFsStatus_.wlock();
      cached->update_ = RelativeTime{};
      cached->status_.reset();
    }
    clearGcSamples();
    storage_ =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster_->meta().getStorageClientSharedPtr());
    ASSERT_NE(storage_, nullptr);
    for (const auto &node : cluster_->mgmtdClient()->getRoutingInfo()->getNodeBy(
             flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode())) {
      nodes_.emplace_back(node.app.nodeId);
    }
    ASSERT_GT(nodes_.size(), 1);
  }

  void TearDown() override {
    cluster_.reset();
    MetaTestBase::TearDown();
  }

  static storage::SpaceInfo disk(const std::string &path,
                                 uint64_t capacity,
                                 uint64_t free,
                                 std::vector<flat::TargetId> targets) {
    return {.path = path, .capacity = capacity, .free = free, .available = free, .targetIds = std::move(targets)};
  }

  void report(std::vector<storage::SpaceInfo> spaces) {
    auto guard = storage_->spaceInfoRspMap_.wlock();
    guard->clear();
    for (auto node : nodes_) {
      guard->emplace(node, storage::SpaceInfoRsp{.spaceInfos = peerSpaces_});
    }
    guard->at(nodes_.front()) = storage::SpaceInfoRsp{.spaceInfos = std::move(spaces)};
  }

  void reportPeer(Result<storage::SpaceInfoRsp> reply) {
    storage_->spaceInfoRspMap_.wlock()->at(nodes_.back()) = std::move(reply);
  }

  CoTask<void> expectSpace(uint64_t capacity, uint64_t free) {
    CO_ASSERT_OK(co_await helper_->updateStatFs());
    auto rsp = co_await helper_->statFs(SUPER_USER, std::chrono::seconds(30));
    CO_ASSERT_OK(rsp);
    CO_ASSERT_EQ(rsp->capacity, capacity);
    CO_ASSERT_EQ(rsp->free, free);
    CO_ASSERT_EQ(rsp->used, capacity - free);
  }

  void useSteps() {
    alloc().set_min_resync_target_id(100);
    alloc().set_max_resync_target_id(200);
    peerSpaces_ = {backup_};  // Complete responses; only the explicitly reported data disks count.
    ASSERT_TRUE(gc().set_gc_file_delay_steps(GcConfig().gc_file_delay_steps()));
  }

  void refreshDelays() { cluster_->meta().getGcManager().refreshGcDelays(); }
  Duration cachedDelay(Type type = Type::EntryFile) {
    return cluster_->meta().getGcManager().queues_->entryDelay(type);
  }
  Duration delay(Type type = Type::EntryFile) {
    refreshDelays();
    return cachedDelay(type);
  }
  void stopGcScanners() { cluster_->meta().getGcManager().queues_->stopAndJoin(); }
  // Both base-delay gauges; the fixture is a friend so it can read the private recorders.
  static std::vector<monitor::Sample> delayGaugeSamples() {
    std::vector<monitor::Sample> samples;
    GcManager::gcFileDelayMs_.collect(samples);
    GcManager::gcDirectoryDelayMs_.collect(samples);
    return samples;
  }
  void clearGcSamples() { helper_->spaceSamples_.wlock()->clear(); }
  void expireSample() {
    auto samples = helper_->spaceSamples_.wlock();
    for (auto &[id, sample] : *samples) {
      sample.update = RelativeTime{};
    }
  }
  void agePeerHistory(Duration age) {
    helper_->spaceSamples_.wlock()->at(flat::NodeId(nodes_.back())).update = RelativeTime::now() - age;
  }
  RelativeTime peerSampleTime() { return helper_->spaceSamples_.rlock()->at(flat::NodeId(nodes_.back())).update; }
  void expectInvalidDiskDeath() {
    const auto previous = ::testing::FLAGS_gtest_death_test_style;
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEATH(folly::coro::blockingWait(helper_->updateStatFs()),
                 "invalid disk space, node .*path .*capacity .*free");
    ::testing::FLAGS_gtest_death_test_style = previous;
  }
  void setAllStorageStatus(flat::NodeStatus status) {
    auto routing = cluster_->mgmtdClient()->cloneRoutingInfo();
    for (auto &[id, node] : routing->raw()->nodes) {
      if (node.type == flat::NodeType::STORAGE) {
        node.status = status;
        node.lastHeartbeatTs = UtcTime{};
      }
    }
    cluster_->mgmtdClient()->setRoutingInfo(std::move(routing));
  }
  CoTryTask<void> refreshHelper(FileHelper &helper) { return helper.updateStatFs(); }
  RelativeTime firstSampleTime(FileHelper &helper) {
    return helper.spaceSamples_.rlock()->at(flat::NodeId(nodes_.front())).update;
  }
  void setPeerStatus(flat::NodeStatus status) {
    auto routing = cluster_->mgmtdClient()->cloneRoutingInfo();
    routing->raw()->nodes.at(flat::NodeId(nodes_.back())).status = status;
    cluster_->mgmtdClient()->setRoutingInfo(std::move(routing));
  }
  void expireStatFsSnapshot() { helper_->cachedFsStatus_.wlock()->update_ = RelativeTime{}; }
  bool hasPeerHistory() { return helper_->spaceSamples_.rlock()->contains(flat::NodeId(nodes_.back())); }
  GcConfig &gc() { return config_.mock_meta().gc(); }
  BalancedChainAllocator::Config &alloc() { return config_.mock_meta().balanced_chain_allocator(); }

  MockCluster::Config config_;
  std::unique_ptr<MockCluster> cluster_;
  FileHelper *helper_ = nullptr;
  std::shared_ptr<storage::client::StorageClientInMem> storage_;
  std::vector<storage::NodeId> nodes_;
  std::vector<storage::SpaceInfo> peerSpaces_;
  const storage::SpaceInfo normal_ = disk("/normal", 100, 50, {flat::TargetId(99)});
  const storage::SpaceInfo backup_ = disk("/backup", 200, 5, {flat::TargetId(100), flat::TargetId(199)});
};

TEST_F(TestFileHelperStatFs, backupDisks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({normal_,
            backup_,
            disk("/upper", 300, 150, {flat::TargetId(200)}),
            disk("/mixed", 400, 100, {flat::TargetId(150), flat::TargetId(50)}),
            disk("/empty", 500, 250, {})});
    co_await expectSpace(1500, 555);  // Unset range preserves all disks.
    alloc().set_min_resync_target_id(100);
    co_await expectSpace(1500, 555);  // One bound does not activate the rule.
    alloc().set_max_resync_target_id(200);
    co_await expectSpace(1300, 550);  // Only the dedicated backup disk is excluded.
    CO_ASSERT_EQ(delay(), 5_min);
    alloc().set_max_resync_target_id(100);
    co_await expectSpace(1500, 555);  // Equal bounds disable filtering on refresh.
    alloc().set_min_resync_target_id(300);
    co_await expectSpace(1500, 555);  // Reversed bounds also mean no rule.
    alloc().set_min_resync_target_id(100);
    alloc().set_max_resync_target_id(200);
    report({backup_});
    co_await expectSpace(0, 0);
    CO_ASSERT_EQ(delay(), 5_min);  // Excluded capacity is not evidence of a full disk.
  }());
}

TEST_F(TestFileHelperStatFs, LegacyUsesFullestDataDisk) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    alloc().set_min_resync_target_id(100);
    alloc().set_max_resync_target_id(200);
    report({disk("/normal", 100, 1, {flat::TargetId(99)}), disk("/backup", 200, 200, {flat::TargetId(100)})});
    co_await expectSpace(100, 1);
    CO_ASSERT_EQ(delay(), 0_s);
    alloc().set_max_resync_target_id(100);
    co_await expectSpace(300, 201);
    CO_ASSERT_EQ(delay(), 0_s);  // Full disk wins over free peers even in legacy mode.
  }());
}

TEST_F(TestFileHelperStatFs, DefaultDelayBoundaries) {
  useSteps();
  ASSERT_TRUE(gc().set_gc_directory_delay_steps(GcConfig().gc_directory_delay_steps()));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto [free, expected] : std::vector<std::pair<uint64_t, Duration>>{{100, 12_h},
                                                                            {51, 12_h},
                                                                            {50, 6_h},
                                                                            {26, 6_h},
                                                                            {25, 1_h},
                                                                            {16, 1_h},
                                                                            {15, 30_min},
                                                                            {11, 30_min},
                                                                            {10, 5_min},
                                                                            {6, 5_min},
                                                                            {5, 1_min},
                                                                            {0, 1_min}}) {
      SCOPED_TRACE(free);
      report({disk("/data", 100, free, {flat::TargetId(99)})});
      co_await expectSpace(100, free);
      CO_ASSERT_EQ(delay(), expected);
      CO_ASSERT_EQ(delay(Type::EntryDir), expected);
    }
  }());
}

TEST_F(TestFileHelperStatFs, FullestDiskAcrossNodes) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({normal_});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/remote-full", 100, 0, {flat::TargetId(200)})}});
    co_await expectSpace(200, 50);
    CO_ASSERT_EQ(delay(), 1_min);
  }());
}

TEST_F(TestFileHelperStatFs, IndependentPoliciesAndHotUpdates) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    gc().set_gc_directory_delay(1_min);
    CO_ASSERT_OK(gc().update(toml::parse(R"(
      gc_directory_delay_steps = [
        {used_ratio = 0.0, delay = "2h"},
        {used_ratio = 0.75, delay = "10min"},
        {used_ratio = 0.95, delay = "0s"},
      ]
    )"),
                             true));
    report({disk("/data", 100, 25, {flat::TargetId(99)})});
    co_await expectSpace(100, 25);
    CO_ASSERT_EQ(delay(), 1_h);
    CO_ASSERT_EQ(delay(Type::EntryDir), 10_min);
    report({normal_, backup_});
    co_await expectSpace(100, 50);
    CO_ASSERT_EQ(delay(), 6_h);
    CO_ASSERT_EQ(delay(Type::EntryDir), 2_h);
    CO_ASSERT_EQ(delay(Type::EntryBlob), 6_h + 30_min);
    for (auto type : {Type::ExecFile, Type::ExecDir, Type::Retry}) {
      CO_ASSERT_EQ(cachedDelay(type), 0_s);
    }
    expireSample();
    CO_ASSERT_EQ(delay(), 5_min);
    CO_ASSERT_EQ(delay(Type::EntryDir), 1_min);
    co_await expectSpace(100, 50);
    CO_ASSERT_TRUE(gc().set_gc_file_delay_steps({}));
    CO_ASSERT_EQ(delay(Type::EntryDir), 2_h);
    CO_ASSERT_EQ(delay(), 5_min);
    CO_ASSERT_EQ(delay(Type::EntryBlob), 35_min);  // Empty steps still add the extra window.
    CO_ASSERT_TRUE(gc().set_gc_directory_delay_steps({}));
    CO_ASSERT_EQ(delay(Type::EntryDir), 1_min);
  }());
}

TEST_F(TestFileHelperStatFs, ExpiredSamplesAndRecovery) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);
    expireSample();
    CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 5_min);
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);
    report({disk("/full", 100, 0, {flat::TargetId(99)})});
    co_await expectSpace(100, 0);
    expireSample();
    CO_ASSERT_EQ(delay(), 5_min);  // Expired pressure must not keep shortening the fallback.
    report({normal_});
    co_await expectSpace(100, 50);
    CO_ASSERT_EQ(delay(), 6_h);
  }());
}

TEST_F(TestFileHelperStatFs, DefaultDirectoryDelayFallsBackWithoutSamples) {
  useSteps();
  GcConfig defaults;
  ASSERT_TRUE(gc().set_gc_directory_delay(defaults.gc_directory_delay()));
  ASSERT_TRUE(gc().set_gc_directory_delay_steps(defaults.gc_directory_delay_steps()));
  EXPECT_EQ(defaults.gc_directory_delay(), 5_min);
  EXPECT_EQ(defaults.gc_directory_delay(), defaults.gc_file_delay());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_EQ(delay(Type::EntryDir), 5_min);
    report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(Type::EntryDir), 12_h);
    expireSample();
    CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(Type::EntryDir), 5_min);
  }());
}

TEST_F(TestFileHelperStatFs, IncompleteSamplesAndRecovery) {
  useSteps();
  gc().set_space_sample_ttl(0_s);  // Explicit opt-out retains immediate fallback.
  folly::coro::blockingWait([&]() -> CoTask<void> {
    gc().set_gc_directory_delay(1_min);
    CO_ASSERT_OK(gc().update(toml::parse(R"(
      gc_directory_delay_steps = [
        {used_ratio = 0.0, delay = "2h"},
        {used_ratio = 0.95, delay = "0s"},
      ]
    )"),
                             true));
    for (bool emptyReply : {true, false}) {
      SCOPED_TRACE(emptyReply ? "empty response" : "RPC failure");
      report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
      co_await expectSpace(100, 100);
      CO_ASSERT_EQ(delay(), 12_h);
      if (emptyReply)
        reportPeer(storage::SpaceInfoRsp{});
      else
        reportPeer(makeError(StorageClientCode::kResourceBusy));
      co_await expectSpace(100, 100);
      CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 5_min);  // Do not retain the last complete sample's long delay.
      CO_ASSERT_EQ(delay(Type::EntryDir), 1_min);
      CO_ASSERT_EQ(delay(Type::EntryBlob), 35_min);
      storage_->spaceInfoRspMap_.wlock()->at(nodes_.front()) =
          storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {flat::TargetId(99)})}};
      co_await expectSpace(100, 0);
      CO_ASSERT_EQ(delay(), 1_min);  // Known pressure still wins.
      CO_ASSERT_EQ(delay(Type::EntryDir), 1_ns);
      report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
      co_await expectSpace(100, 100);
      CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 12_h);
      CO_ASSERT_EQ(delay(Type::EntryDir), 2_h);
    }
  }());
}

TEST_F(TestFileHelperStatFs, MissingAndInvalidCapacity) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_EQ(delay(), 5_min);  // No initial sample.
    report({backup_});
    co_await expectSpace(0, 0);
    CO_ASSERT_FALSE(helper_->gcSpaceStatus().minFreeRatio.has_value());
    CO_ASSERT_EQ(delay(), 5_min);
    for (auto invalid : {disk("/zero", 0, 0, {}),
                         disk("/zero-with-free", 0, 101, {}),
                         disk("/invalid-backup", 0, 0, {flat::TargetId(100)})}) {
      report({invalid});
      if constexpr (folly::kIsDebug) {
        expectInvalidDiskDeath();
        continue;
      }
      co_await expectSpace(0, 0);
      CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 5_min);
    }
  }());
}

TEST_F(TestFileHelperStatFs, LogicalFreeAboveCapacityIsClamped) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/logical-free", 100, 110, {})});
    co_await expectSpace(100, 100);
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 12_h);
    // The clamped sample is reusable; a non-atomic space report is not a missing node.
    storage_->spaceInfoRspMap_.wlock()->at(nodes_.front()) = makeError(StorageClientCode::kResourceBusy);
    co_await expectSpace(0, 0);
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 1);
    CO_ASSERT_EQ(delay(), 12_h);
  }());
}

TEST_F(TestFileHelperStatFs, TransientFailuresUseHistoryUntilExpiry) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // A node never sampled successfully cannot borrow another node's healthy space.
    report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
    reportPeer(makeError(StorageClientCode::kResourceBusy));
    co_await expectSpace(100, 100);
    CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 5_min);
    for (bool emptyReply : {false, true}) {
      SCOPED_TRACE(emptyReply ? "empty response" : "RPC failure");
      reportPeer(storage::SpaceInfoRsp{.spaceInfos = {normal_}});
      co_await expectSpace(200, 150);
      CO_ASSERT_EQ(delay(), 6_h);
      if (emptyReply)
        reportPeer(storage::SpaceInfoRsp{});
      else
        reportPeer(makeError(StorageClientCode::kResourceBusy));
      agePeerHistory(14_min);
      const auto lastSuccess = peerSampleTime();
      for (int attempt = 0; attempt < 2; ++attempt) {
        co_await expectSpace(100, 100);  // History is excluded from statfs totals.
        CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
        CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 1);
        CO_ASSERT_EQ(delay(), 6_h);
        CO_ASSERT_TRUE(peerSampleTime() == lastSuccess);  // Failed retries never renew the TTL.
      }
      agePeerHistory(16_min);
      co_await expectSpace(100, 100);
      CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 5_min);
      reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/recovered", 100, 100, {flat::TargetId(200)})}});
      co_await expectSpace(200, 200);
      CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 0);
      CO_ASSERT_EQ(delay(), 12_h);
    }
  }());
}

TEST_F(TestFileHelperStatFs, FreshPressureStillShortensHistoryPolicy) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {normal_}});
    co_await expectSpace(200, 150);
    reportPeer(makeError(StorageClientCode::kResourceBusy));
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 6_h);
    storage_->spaceInfoRspMap_.wlock()->at(nodes_.front()) =
        storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {flat::TargetId(99)})}};
    co_await expectSpace(100, 0);
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 1_min);
    agePeerHistory(16_min);
    co_await expectSpace(100, 0);
    CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 1_min);  // Expiring history must not lengthen an observed high-pressure delay.
  }());
}

TEST_F(TestFileHelperStatFs, InvalidDisksAreFilteredBeforeCaching) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {normal_}});
    co_await expectSpace(200, 150);
    agePeerHistory(14_min);
    const auto lastSuccess = peerSampleTime();
    for (auto invalid : {disk("/invalid", 0, 0, {}), disk("/invalid", 0, 101, {})}) {
      reportPeer(storage::SpaceInfoRsp{.spaceInfos = {invalid}});
      if constexpr (folly::kIsDebug) {
        expectInvalidDiskDeath();
        continue;
      }
      co_await expectSpace(100, 100);
      CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 6_h);
      CO_ASSERT_TRUE(peerSampleTime() == lastSuccess);  // Filtering everything out does not renew history.
    }
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {}), disk("/invalid", 0, 101, {})}});
    if constexpr (folly::kIsDebug) {
      expectInvalidDiskDeath();
      co_return;
    }
    co_await expectSpace(200, 100);  // Both statfs and GC exclude the invalid disk.
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 0);
    CO_ASSERT_EQ(delay(), 1_min);
    CO_ASSERT_TRUE(peerSampleTime() > lastSuccess);  // The remaining valid disks form a new sample.
  }());
}

TEST_F(TestFileHelperStatFs, InactiveNodesUseHistoryOnlyUntilExpiry) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {normal_}});
    co_await expectSpace(200, 150);
    for (auto status : {flat::NodeStatus::HEARTBEAT_FAILED, flat::NodeStatus::HEARTBEAT_CONNECTING}) {
      setPeerStatus(status);
      co_await expectSpace(100, 100);
      CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 6_h);
    }
    agePeerHistory(16_min);
    // Policy refresh enforces expiry and current routing without another space RPC.
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 0);
    CO_ASSERT_EQ(delay(), 12_h);
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);
    setPeerStatus(flat::NodeStatus::DISABLED);
    co_await expectSpace(100, 100);
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 12_h);
    CO_ASSERT_FALSE(hasPeerHistory());
    setPeerStatus(flat::NodeStatus::HEARTBEAT_CONNECTED);
    co_await expectSpace(200, 150);
    CO_ASSERT_EQ(delay(), 6_h);
    auto routing = cluster_->mgmtdClient()->cloneRoutingInfo();
    routing->raw()->nodes.erase(flat::NodeId(nodes_.back()));
    cluster_->mgmtdClient()->setRoutingInfo(std::move(routing));
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);
    CO_ASSERT_FALSE(hasPeerHistory());
  }());
}

TEST_F(TestFileHelperStatFs, HistoryTtlHotUpdateAndPolicyRefreshExpiry) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_EQ(gc().space_sample_ttl(), 15_min);
    report({disk("/healthy", 100, 100, {flat::TargetId(99)})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {normal_}});
    co_await expectSpace(200, 150);
    expireStatFsSnapshot();
    CO_ASSERT_EQ(delay(), 6_h);  // GC has its own TTL, independent of the statfs snapshot TTL.
    reportPeer(makeError(StorageClientCode::kResourceBusy));
    agePeerHistory(8_min);
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 6_h);
    CO_ASSERT_OK(gc().update(toml::parse("space_sample_ttl = '5min'"), true));
    CO_ASSERT_EQ(delay(), 5_min);  // Applies at policy refresh without another space RPC.
    CO_ASSERT_OK(gc().update(toml::parse("space_sample_ttl = '10min'"), true));
    CO_ASSERT_EQ(delay(), 6_h);
    CO_ASSERT_OK(gc().update(toml::parse("space_sample_ttl = '0s'"), true));
    CO_ASSERT_EQ(delay(), 5_min);
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 5_min);
    CO_ASSERT_FALSE(gc().update(toml::parse("space_sample_ttl = '-1s'"), true));
    CO_ASSERT_EQ(gc().space_sample_ttl(), 0_s);
    CO_ASSERT_OK(gc().update(toml::parse("space_sample_ttl = '10min'"), true));
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 6_h);
    expireSample();
    CO_ASSERT_EQ(delay(), 5_min);  // Policy refresh enforces expiry between space RPC rounds.
  }());
}

TEST_F(TestFileHelperStatFs, HistoryUsesCurrentBackupRange) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    peerSpaces_ = {disk("/healthy", 100, 100, {flat::TargetId(99)})};
    report(peerSpaces_);
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/previous-data", 100, 0, {flat::TargetId(200)})}});
    const auto healthyCapacity = (nodes_.size() - 1) * 100;
    co_await expectSpace(healthyCapacity + 100, healthyCapacity);
    reportPeer(makeError(StorageClientCode::kResourceBusy));
    co_await expectSpace(healthyCapacity, healthyCapacity);
    CO_ASSERT_EQ(delay(), 1_min);
    alloc().set_min_resync_target_id(200);
    alloc().set_max_resync_target_id(201);
    co_await expectSpace(healthyCapacity, healthyCapacity);
    CO_ASSERT_EQ(delay(), 12_h);  // Reclassify raw historical targets using the hot-updated range.
    alloc().set_min_resync_target_id(100);
    alloc().set_max_resync_target_id(200);
    co_await expectSpace(healthyCapacity, healthyCapacity);
    CO_ASSERT_EQ(delay(), 1_min);
  }());
}

TEST_F(TestFileHelperStatFs, ExpiredPressureUsesCurrentNodeState) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto status : {flat::NodeStatus::HEARTBEAT_CONNECTED,
                        flat::NodeStatus::HEARTBEAT_FAILED,
                        flat::NodeStatus::HEARTBEAT_CONNECTING}) {
      SCOPED_TRACE(magic_enum::enum_name(status));
      setPeerStatus(flat::NodeStatus::HEARTBEAT_CONNECTED);
      report({disk("/healthy", 100, 100, {})});
      reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {})}});
      co_await expectSpace(200, 100);
      CO_ASSERT_EQ(delay(), 1_min);
      reportPeer(makeError(StorageClientCode::kResourceBusy));
      setPeerStatus(status);
      co_await expectSpace(100, 100);
      agePeerHistory(14_min);
      CO_ASSERT_EQ(delay(), 1_min);
      agePeerHistory(16_min);
      const bool active = status == flat::NodeStatus::HEARTBEAT_CONNECTED;
      CO_ASSERT_EQ(helper_->gcSpaceStatus().complete, !active);
      CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 0);
      CO_ASSERT_EQ(delay(), active ? 5_min : 12_h);
      // The next policy refresh sees recovery without another statfs round.
      setPeerStatus(flat::NodeStatus::HEARTBEAT_CONNECTED);
      CO_ASSERT_EQ(delay(), 5_min);
      reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/still-full", 100, 0, {})}});
      co_await expectSpace(200, 100);
      CO_ASSERT_EQ(delay(), 1_min);
    }
  }());
}

TEST_F(TestFileHelperStatFs, ColdStartIgnoresOnlyInactiveNodes) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto status : {flat::NodeStatus::HEARTBEAT_FAILED, flat::NodeStatus::HEARTBEAT_CONNECTING}) {
      SCOPED_TRACE(magic_enum::enum_name(status));
      clearGcSamples();  // A fresh meta has no space history or offline timer to restore.
      setPeerStatus(status);
      report({disk("/healthy", 100, 100, {})});
      reportPeer(makeError(StorageClientCode::kResourceBusy));
      CO_ASSERT_EQ(delay(), 5_min);  // No data disks sampled yet.
      co_await expectSpace(100, 100);
      CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 12_h);
      setPeerStatus(flat::NodeStatus::HEARTBEAT_CONNECTED);
      CO_ASSERT_FALSE(helper_->gcSpaceStatus().complete);
      CO_ASSERT_EQ(delay(), 5_min);
      co_await expectSpace(100, 100);
      CO_ASSERT_EQ(delay(), 5_min);
      reportPeer(storage::SpaceInfoRsp{.spaceInfos = {normal_}});
      co_await expectSpace(200, 150);
      CO_ASSERT_EQ(delay(), 6_h);
    }
  }());
}

TEST_F(TestFileHelperStatFs, MgmtdAndMetaRestartDoNotRequireHeartbeatHistory) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {})}});
    co_await expectSpace(200, 100);
    setAllStorageStatus(flat::NodeStatus::HEARTBEAT_CONNECTING);
    co_await expectSpace(0, 0);
    CO_ASSERT_EQ(delay(), 1_min);  // A live meta still has valid history after mgmtd restarts.
    clearGcSamples();
    CO_ASSERT_EQ(delay(), 5_min);  // Both restarted: an empty participating set is unknown.
    co_await expectSpace(0, 0);
    CO_ASSERT_EQ(delay(), 5_min);
    auto routing = cluster_->mgmtdClient()->cloneRoutingInfo();
    routing->raw()->nodes.at(flat::NodeId(nodes_.front())).status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    cluster_->mgmtdClient()->setRoutingInfo(std::move(routing));
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);  // Still-connecting peers without samples do not cap retention.
    setPeerStatus(flat::NodeStatus::HEARTBEAT_CONNECTED);
    CO_ASSERT_EQ(delay(), 5_min);
    co_await expectSpace(200, 100);
    CO_ASSERT_EQ(delay(), 1_min);
  }());
}

TEST_F(TestFileHelperStatFs, FilteredReplyReplacesTheOldSample) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/previously-full", 100, 0, {})}});
    co_await expectSpace(200, 100);
    CO_ASSERT_EQ(delay(), 1_min);
    agePeerHistory(14_min);
    const auto lastSuccess = peerSampleTime();
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/valid", 100, 100, {}), disk("/previously-full", 0, 0, {})}});
    if constexpr (folly::kIsDebug) {
      expectInvalidDiskDeath();
      co_return;
    }
    co_await expectSpace(200, 200);
    CO_ASSERT_TRUE(peerSampleTime() > lastSuccess);
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(delay(), 12_h);  // The invalid disk's previous pressure is not merged back in.
    reportPeer(makeError(StorageClientCode::kResourceBusy));
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);  // Subsequent failures reuse only the filtered sample.
    agePeerHistory(16_min);
    CO_ASSERT_EQ(delay(), 5_min);
    setPeerStatus(flat::NodeStatus::HEARTBEAT_FAILED);
    CO_ASSERT_EQ(delay(), 12_h);
  }());
}

TEST_F(TestFileHelperStatFs, BackupOnlyNodesFollowTheSameSampleLifetime) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    co_await expectSpace(100, 100);
    reportPeer(makeError(StorageClientCode::kResourceBusy));
    co_await expectSpace(100, 100);
    CO_ASSERT_EQ(delay(), 12_h);  // Valid backup-only history is a complete zero-pressure sample.
    agePeerHistory(16_min);
    CO_ASSERT_EQ(delay(), 5_min);  // An active node's old disk roles cannot prove its current contents.
    setPeerStatus(flat::NodeStatus::HEARTBEAT_FAILED);
    CO_ASSERT_EQ(delay(), 12_h);
    report({backup_});
    co_await expectSpace(0, 0);
    CO_ASSERT_EQ(delay(), 5_min);  // No data disks after filtering still means fallback.
  }());
}

TEST_F(TestFileHelperStatFs, ZeroTtlIgnoresInactiveNodesWithoutHistory) {
  useSteps();
  gc().set_space_sample_ttl(0_s);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {})}});
    co_await expectSpace(200, 100);
    CO_ASSERT_EQ(delay(), 1_min);
    setPeerStatus(flat::NodeStatus::HEARTBEAT_FAILED);
    CO_ASSERT_EQ(delay(), 12_h);
    co_await expectSpace(100, 100);
    setPeerStatus(flat::NodeStatus::HEARTBEAT_CONNECTED);
    CO_ASSERT_EQ(delay(), 5_min);  // History remains disabled even after the node returns.
    co_await expectSpace(200, 100);
    CO_ASSERT_EQ(delay(), 1_min);
    expireSample();
    CO_ASSERT_EQ(delay(), 5_min);  // Expired current pressure is also discarded with TTL=0.
  }());
}

TEST_F(TestFileHelperStatFs, PolicyRefreshExpiresSamplesWithoutSampling) {
  useSteps();
  gc().set_space_sample_ttl(1_min);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {})}});
    co_await expectSpace(200, 100);
    setPeerStatus(flat::NodeStatus::HEARTBEAT_FAILED);
    agePeerHistory(59_s);
    CO_ASSERT_EQ(delay(), 1_min);
    co_await folly::coro::sleep(std::chrono::milliseconds(1100));
    CO_ASSERT_EQ(cachedDelay(), 1_min);  // Scans keep the published value until policy refresh.
    CO_ASSERT_TRUE(helper_->gcSpaceStatus().complete);
    CO_ASSERT_EQ(helper_->gcSpaceStatus().historyNodes, 0);
    CO_ASSERT_EQ(delay(), 12_h);
  }());
}

TEST_F(TestFileHelperStatFs, ScansUsePublishedDelaysUntilPolicyRefresh) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    co_await expectSpace(100, 100);
    refreshDelays();
    CO_ASSERT_EQ(cachedDelay(), 12_h);
    report({disk("/full", 100, 0, {})});
    co_await expectSpace(100, 0);
    CO_ASSERT_EQ(cachedDelay(), 12_h);  // Storage replies cannot recompute delay on the scan path.
    refreshDelays();
    CO_ASSERT_EQ(cachedDelay(), 1_min);
    CO_ASSERT_EQ(cachedDelay(Type::EntryDir), 1_ns);
    CO_ASSERT_EQ(cachedDelay(Type::EntryBlob), 31_min);
    gc().set_blob_dir_gc_delay(1_h);
    CO_ASSERT_EQ(cachedDelay(Type::EntryBlob), 31_min);
    refreshDelays();
    CO_ASSERT_EQ(cachedDelay(Type::EntryBlob), 1_h + 1_min);
  }());
}

// The base delay gauges report the published value, including an explicit zero: dashboards and
// alerts read them instead of recomputing the policy.
TEST_F(TestFileHelperStatFs, DelayGaugesPublishBaseDelayIncludingZero) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto expectGauges = [&](Duration file, Duration directory) {
      auto samples = delayGaugeSamples();
      size_t found = 0;
      for (const auto &sample : samples) {
        if (sample.name == "meta_server.gc_file_delay_ms") {
          EXPECT_EQ(sample.number(), file.asMs().count());
          ++found;
        } else if (sample.name == "meta_server.gc_directory_delay_ms") {
          EXPECT_EQ(sample.number(), directory.asMs().count());
          ++found;
        }
      }
      EXPECT_EQ(found, 2);  // Zero must be an explicit sample, never an absent or stale gauge.
    };
    report({disk("/healthy", 100, 100, {})});
    co_await expectSpace(100, 100);
    refreshDelays();
    expectGauges(12_h, 0_s);
    report({disk("/full", 100, 0, {})});
    co_await expectSpace(100, 0);
    refreshDelays();
    expectGauges(1_min, 0_s);
    // The blob extra wait is not part of the file base delay.
    CO_ASSERT_EQ(cachedDelay(Type::EntryBlob), 31_min);
    expectGauges(1_min, 0_s);
  }());
}

TEST_F(TestFileHelperStatFs, BackgroundRefreshRunsWithoutScannersOrSpaceRpcs) {
  useSteps();
  stopGcScanners();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    reportPeer(storage::SpaceInfoRsp{.spaceInfos = {disk("/full", 100, 0, {})}});
    co_await expectSpace(200, 100);
    refreshDelays();
    CO_ASSERT_EQ(cachedDelay(), 1_min);
    setPeerStatus(flat::NodeStatus::HEARTBEAT_FAILED);
    agePeerHistory(16_min);
    gc().set_enable(true);
    const auto deadline = RelativeTime::now() + 5_s;
    while (cachedDelay() != 12_h && RelativeTime::now() < deadline) {
      co_await folly::coro::sleep(std::chrono::milliseconds(20));
    }
    CO_ASSERT_EQ(cachedDelay(), 12_h);  // Only the independent background task can publish this change.
    gc().set_enable(false);
  }());
}

TEST_F(TestFileHelperStatFs, MissingRoutingNeverLooksLikeAnEmptyCluster) {
  useSteps();
  auto mgmtd = std::make_shared<hf3fs::tests::FakeMgmtdClient>();
  mgmtd->setRoutingInfo(cluster_->mgmtdClient()->getRoutingInfo());
  FileHelper helper(config_.mock_meta(), mgmtd, storage_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    report({disk("/healthy", 100, 100, {})});
    CO_ASSERT_OK(co_await refreshHelper(helper));
    CO_ASSERT_TRUE(helper.gcSpaceStatus().complete);
    auto routing = mgmtd->getRoutingInfo();
    mgmtd->setRoutingInfo(nullptr);
    const auto missing = helper.gcSpaceStatus();
    CO_ASSERT_FALSE(missing.complete);
    CO_ASSERT_FALSE(missing.minFreeRatio.has_value());
    mgmtd->setRoutingInfo(std::move(routing));
    CO_ASSERT_TRUE(helper.gcSpaceStatus().complete);
  }());
}

TEST_F(TestFileHelperStatFs, CustomDelayBoundariesUseUsedBytes) {
  useSteps();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(gc().update(toml::parse(R"(
      gc_file_delay_steps = [
        {used_ratio = 0.0, delay = "12h"},
        {used_ratio = 0.1, delay = "6h"},
        {used_ratio = 0.2, delay = "1h"},
      ]
    )"),
                             true));
    for (auto [free, expected] : std::vector<std::pair<uint64_t, Duration>>{{91, 12_h},
                                                                            {90, 6_h},
                                                                            {89, 6_h},
                                                                            {81, 6_h},
                                                                            {80, 1_h},
                                                                            {79, 1_h}}) {
      report({disk("/data", 100, free, {})});
      co_await expectSpace(100, free);
      CO_ASSERT_EQ(delay(), expected);
    }
  }());
}

TEST_F(TestFileHelperStatFs, SampleAgeStartsAtEachRpcCompletion) {
  class DelayedSpaceClient : public storage::client::StorageClientInMem {
   public:
    using StorageClientInMem::StorageClientInMem;
    storage::NodeId slowNode;
    RelativeTime slowCompletion;
    CoTryTask<storage::SpaceInfoRsp> querySpaceInfo(storage::NodeId node) override {
      if (node == slowNode) {
        co_await folly::coro::sleep(std::chrono::milliseconds(100));
        slowCompletion = RelativeTime::now();
        co_return makeError(StorageClientCode::kResourceBusy);
      }
      storage::SpaceInfoRsp rsp;
      rsp.spaceInfos.push_back({.path = "/data", .capacity = 100, .free = 50});
      co_return rsp;
    }
  };
  storage::client::StorageClient::Config storageConfig;
  auto client = std::make_shared<DelayedSpaceClient>(ClientId(), storageConfig, *cluster_->mgmtdClient());
  client->slowNode = nodes_.back();
  FileHelper helper(config_.mock_meta(), cluster_->mgmtdClient(), client);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await refreshHelper(helper));
    CO_ASSERT_TRUE(firstSampleTime(helper) < client->slowCompletion);
  }());
}

template <typename KV>
class TestFileHelper : public MetaTestBase<KV> {};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestFileHelper, KVTypes);

TYPED_TEST(TestFileHelper, sync) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto &fileHelper = cluster.meta().getFileHelper();
    auto &storage = cluster.meta().getStorageClient();

    for (size_t i = 0; i < 100; i++) {
      auto result = co_await meta.create({SUPER_USER, fmt::format("file-{}", i), std::nullopt, O_RDONLY, p644});
      CO_ASSERT_OK(result);

      auto inode = Inode(result->stat);
      auto offset = folly::Random::rand64(100ULL << 30);
      auto length = folly::Random::rand64(16ULL << 20);
      co_await randomWrite(meta, storage, inode, offset, length);
      size_t total = offset + length;

      FAULT_INJECTION_SET(10, 10);
      while (true) {
        auto stat = co_await meta.stat({SUPER_USER, inode.id, AtFlags()});
        CO_ASSERT_OK(stat);
        auto result = co_await fileHelper.queryLength({}, stat->stat, nullptr);
        if (!result.hasError()) {
          CO_ASSERT_EQ(*result, total);
          break;
        }
      }
    }
  }());
}
TYPED_TEST(TestFileHelper, remove) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    auto &fileHelper = cluster.meta().getFileHelper();
    auto &storage = cluster.meta().getStorageClient();
    auto mgmtd = cluster.mgmtdClient();

    struct File {
      Inode inode;
      size_t chunks = 0;
      size_t length = 0;
    };
    std::map<size_t, File> files;
    for (size_t i = 0; i < 10; i++) {
      auto result = co_await meta.create({SUPER_USER, fmt::format("file-{}", i), std::nullopt, O_RDONLY, p644});
      CO_ASSERT_OK(result);
      File file{result->stat};
      file.inode.asFile().length = folly::Random::rand64(100ULL << 30);
      file.inode.asFile().truncateVer = folly::Random::rand64();
      std::set<size_t> chunks;
      for (size_t i = 0; i < 10; i++) {
        auto offset = folly::Random::rand64(100ULL << 30);
        auto length = folly::Random::rand64(16ULL << 20);
        co_await randomWrite(meta, storage, file.inode, offset, length);
        size_t firstChunk = offset / file.inode.asFile().layout.chunkSize.u64();
        size_t lastChunk = folly::divCeil(offset + length, file.inode.asFile().layout.chunkSize.u64());
        for (size_t chunk = firstChunk; chunk < lastChunk; chunk++) {
          if (chunks.contains(chunk)) {
            continue;
          }
          chunks.insert(chunk);
          file.chunks++;
        }
        file.length = std::max(file.length, offset + length);
      }
      files[i] = file;
    }

    size_t total = 0;
    for (auto &[i, file] : files) {
      total += file.chunks;
    }
    auto query = co_await queryTotalChunks(storage, *mgmtd);
    CO_ASSERT_OK(query);
    CO_ASSERT_EQ(*query, total);

    for (size_t i = 0; i < 10; i++) {
      if (folly::Random::oneIn(2)) {
        continue;
      }
      while (true) {
        FAULT_INJECTION_SET(20, 10);
        files[i].inode.asFile().dynStripe = 0;
        auto file = GcFile::fromInode(files[i].inode);
        auto result = co_await fileHelper.remove(storage, file, {}, folly::Random::rand32(8, 16));
        if (!result.hasError()) {
          break;
        }
      }
      total -= files[i].chunks;
      auto query = co_await queryTotalChunks(storage, *mgmtd);
      CO_ASSERT_OK(query);
      CO_ASSERT_EQ(*query, total);
    }
  }());
}
}  // namespace hf3fs::meta::server
