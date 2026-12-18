#include <array>
#include <folly/experimental/coro/BlockingWait.h>

#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

class TestChunkEngineUsage : public UnitTestFabric, public ::testing::Test {
 protected:
  TestChunkEngineUsage()
      : UnitTestFabric(SystemSetupConfig{}) {
    setupConfig_.set_num_chains(4);
    setupConfig_.set_data_paths({folly::fs::temp_directory_path(), folly::fs::temp_directory_path()});
  }

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }

  void expectDiskErrors(std::array<bool, 2> expected) {
    auto &components = StorageServerHelper::components(*storageServers_.front());
    auto usage = folly::coro::blockingWait(components.storageOperator.chunkEngineUsage({}));
    ASSERT_OK(usage);
    ASSERT_EQ(usage->disks.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(usage->disks[i].diskIndex, i);
      EXPECT_EQ(usage->disks[i].diskPath, components.storageTargets.targetPaths()[i].string());
      EXPECT_EQ(usage->disks[i].diskError, expected[i]) << "disk " << i;
      EXPECT_FALSE(usage->disks[i].usageBySize.empty());
    }
  }
};

TEST_F(TestChunkEngineUsage, ReportsDiskErrorsSeparatelyFromOtherOfflineCauses) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto &targetMap = components.targetMap;
  std::array<std::vector<TargetId>, 2> diskTargets;
  auto snapshot = targetMap.snapshot();
  for (const auto &[targetId, target] : snapshot->getTargets()) {
    ASSERT_LT(target.diskIndex, diskTargets.size());
    diskTargets[target.diskIndex].push_back(targetId);
  }
  ASSERT_EQ(diskTargets[0].size(), 2);
  ASSERT_EQ(diskTargets[1].size(), 2);
  expectDiskErrors({false, false});

  ASSERT_OK(targetMap.offlineTarget(diskTargets[0][0]));
  expectDiskErrors({false, false});

  auto routingOfflineId = diskTargets[0][1];
  ASSERT_TRUE(updateRoutingInfo([&](auto &routingInfo) {
    auto &targetInfo = routingInfo.targets.at(routingOfflineId);
    targetInfo.publicState = flat::PublicTargetState::OFFLINE;
    for (auto &[chainId, chain] : routingInfo.chains) {
      for (auto &target : chain.targets) {
        if (target.targetId == routingOfflineId) {
          target.publicState = flat::PublicTargetState::OFFLINE;
          ++chain.chainVersion.toUnderType();
        }
      }
    }
  }));
  auto routingOfflineTarget = targetMap.getByTargetId(routingOfflineId);
  ASSERT_OK(routingOfflineTarget);
  ASSERT_EQ((*routingOfflineTarget)->localState, flat::LocalTargetState::OFFLINE);
  expectDiskErrors({false, false});

  ASSERT_OK(targetMap.offlineTargets(components.storageTargets.targetPaths()[1], "disk_error"));
  expectDiskErrors({false, true});

  // Enabling and removing one target must not hide the other target's disk failure.
  ASSERT_OK(targetMap.enableTarget(diskTargets[1][0], std::nullopt));
  expectDiskErrors({false, true});
  ASSERT_OK(targetMap.removeTarget(diskTargets[1][0]));
  expectDiskErrors({false, true});
  ASSERT_OK(targetMap.removeTarget(diskTargets[1][1]));
  expectDiskErrors({false, false});

  // Graceful shutdown marks targets offline without implying a disk error.
  ASSERT_OK(targetMap.offlineTargets(Path{}));
  expectDiskErrors({false, false});
}

}  // namespace
}  // namespace hf3fs::storage::test
