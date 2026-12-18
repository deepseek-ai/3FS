#include <folly/experimental/TestUtil.h>

#include "storage/service/Components.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

class ManualCheckWorker : public CheckWorker {
 public:
  using CheckWorker::CheckWorker;
  using CheckWorker::reloadOfflineTargets;
};

class TestTargetReload : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.targets().set_target_paths({path_.path()});
    config_.targets().set_allow_disk_without_uuid(true);
    components_ = std::make_unique<Components>(config_);
    worker_ = std::make_unique<ManualCheckWorker>(config_.check_worker(), *components_);
    routing_ = std::make_shared<flat::RoutingInfo>();
    mgmtd_ = std::make_shared<hf3fs::test::FakeMgmtdClient>(routing_);
    components_->mgmtdClient = mgmtd_;

    CPUExecutorGroup executor(1, "reload-test");
    ASSERT_OK(components_->storageTargets.load(executor));
    CreateTargetReq req;
    req.targetId = targetId_;
    req.chainId = originalChainId_;
    ASSERT_OK(components_->storageTargets.create(req));

    ASSERT_OK(updateRouting([&](auto &routing) {
      auto &chain = routing.chains[originalChainId_];
      chain.chainId = originalChainId_;
      chain.chainVersion = ChainVer{1};
      auto &chainTarget = chain.targets.emplace_back();
      chainTarget.targetId = targetId_;
      chainTarget.publicState = flat::PublicTargetState::SERVING;
      auto &info = routing.targets[targetId_];
      info.targetId = targetId_;
      info.chainId = originalChainId_;
      info.publicState = flat::PublicTargetState::SERVING;
    }));
    ASSERT_EQ(target()->localState, flat::LocalTargetState::UPTODATE);
  }

  void TearDown() override {
    worker_.reset();
    // StorageTarget destruction must precede destruction of its chunk engine.
    if (components_) components_->targetMap.release();
    components_.reset();
  }

  std::shared_ptr<const Target> target() { return components_->targetMap.getByTargetId(targetId_).value(); }

  Result<Void> updateRouting(std::function<void(flat::RoutingInfo &)> update) {
    routing_ = std::make_shared<flat::RoutingInfo>(*routing_);
    ++routing_->routingInfoVersion.toUnderType();
    update(*routing_);
    mgmtd_->setRoutingInfo(routing_);
    return components_->refreshRoutingInfo();
  }

  Result<Void> removeFromChain() {
    // FORCE_REMOVE retains the SERVING target info after removing chain membership.
    return updateRouting([&](auto &routing) {
      auto &chain = routing.chains.at(originalChainId_);
      chain.targets.clear();
      ++chain.chainVersion.toUnderType();
    });
  }

  Result<Void> disableTarget() {
    return updateRouting([&](auto &routing) {
      auto &info = routing.targets.at(targetId_);
      info.disabled = true;
      info.disabledTimestamp = UtcTime::now();
    });
  }

  void expectUnloaded() {
    EXPECT_EQ(target()->localState, flat::LocalTargetState::OFFLINE);
    EXPECT_EQ(target()->storageTarget, nullptr);
    EXPECT_EQ(target()->chainId, originalChainId_);
    EXPECT_EQ(target()->publicState, flat::PublicTargetState::SERVING);
  }

  const TargetId targetId_{1};
  const ChainId originalChainId_{1};
  const ChainId destinationChainId_{2};
  folly::test::TemporaryDirectory path_;
  Components::Config config_;
  std::shared_ptr<flat::RoutingInfo> routing_;
  std::shared_ptr<hf3fs::test::FakeMgmtdClient> mgmtd_;
  std::unique_ptr<Components> components_;
  std::unique_ptr<ManualCheckWorker> worker_;
};

TEST_F(TestTargetReload, CrossChainMigrationWaitsForOldRequestsToDrain) {
  auto oldSnapshot = components_->targetMap.snapshot();
  const auto generation = target()->storageTarget->generationId();
  const auto prefix = target()->prefixId;

  ASSERT_OK(removeFromChain());
  ASSERT_EQ(target()->publicState, flat::PublicTargetState::SERVING);
  ASSERT_OK(disableTarget());
  ASSERT_TRUE(target()->disabled);
  worker_->reloadOfflineTargets();
  expectUnloaded();
  ASSERT_FALSE(target()->weakStorageTarget.expired());

  ASSERT_OK(components_->targetMap.enableTarget(targetId_, destinationChainId_));
  ASSERT_FALSE(target()->disabled);
  ASSERT_EQ(target()->moveToChainId, destinationChainId_);
  worker_->reloadOfflineTargets();
  expectUnloaded();
  ASSERT_FALSE(target()->weakStorageTarget.expired());

  oldSnapshot.reset();
  ASSERT_TRUE(target()->weakStorageTarget.expired());
  ASSERT_OK(disableTarget());
  ASSERT_TRUE(target()->disabled);
  worker_->reloadOfflineTargets();
  expectUnloaded();

  ASSERT_OK(components_->targetMap.enableTarget(targetId_, destinationChainId_));
  worker_->reloadOfflineTargets();
  ASSERT_EQ(target()->localState, flat::LocalTargetState::ONLINE);
  ASSERT_NE(target()->storageTarget, nullptr);
  EXPECT_NE(target()->storageTarget->generationId(), generation);
  EXPECT_EQ(target()->chainId, destinationChainId_);
  EXPECT_EQ(target()->storageTarget->chainId(), destinationChainId_);
  EXPECT_EQ(target()->prefixId, prefix);
  EXPECT_EQ(target()->storageTarget->prefixId(), prefix);
  EXPECT_EQ(target()->publicState, flat::PublicTargetState::OFFLINE);

  ASSERT_OK(updateRouting([&](auto &routing) {
    auto &chain = routing.chains[destinationChainId_];
    chain.chainId = destinationChainId_;
    chain.chainVersion = ChainVer{1};
    auto &chainTarget = chain.targets.emplace_back();
    chainTarget.targetId = targetId_;
    chainTarget.publicState = flat::PublicTargetState::SERVING;
    auto &info = routing.targets.at(targetId_);
    info.chainId = destinationChainId_;
    info.disabled = false;
  }));
  EXPECT_EQ(target()->localState, flat::LocalTargetState::UPTODATE);
  EXPECT_EQ(target()->publicState, flat::PublicTargetState::SERVING);
  ASSERT_OK(components_->targetMap.getByChainId(VersionedChainId{destinationChainId_, ChainVer{1}}));
}

TEST_F(TestTargetReload, MissingRoutingDoesNotAuthorizeReload) {
  ASSERT_OK(removeFromChain());
  ASSERT_OK(disableTarget());
  ASSERT_OK(components_->targetMap.enableTarget(targetId_, std::nullopt));
  ASSERT_TRUE(target()->weakStorageTarget.expired());
  worker_->reloadOfflineTargets();
  expectUnloaded();

  ASSERT_OK(updateRouting([](auto &routing) {
    routing.chains.clear();
    routing.targets.clear();
  }));
  worker_->reloadOfflineTargets();
  expectUnloaded();
}

TEST_F(TestTargetReload, SameChainEnableDoesNotAuthorizeReload) {
  ASSERT_OK(removeFromChain());
  ASSERT_OK(disableTarget());
  ASSERT_OK(components_->targetMap.enableTarget(targetId_, originalChainId_));
  ASSERT_TRUE(target()->weakStorageTarget.expired());
  ASSERT_EQ(target()->moveToChainId, originalChainId_);
  worker_->reloadOfflineTargets();
  expectUnloaded();
}

TEST_F(TestTargetReload, PeerSyncingRequiresReloadAndANewerChainVersion) {
  auto oldTarget = target();
  ASSERT_OK(updateRouting([&](auto &routing) {
    auto &chain = routing.chains.at(originalChainId_);
    chain.chainVersion = ChainVer{10};
    chain.targets.front().publicState = flat::PublicTargetState::OFFLINE;
    routing.targets.at(targetId_).publicState = flat::PublicTargetState::OFFLINE;

    auto head = chain.targets.emplace(chain.targets.begin());
    head->targetId = TargetId{2};
    head->publicState = flat::PublicTargetState::SERVING;
    auto &info = routing.targets[head->targetId];
    info.targetId = head->targetId;
    info.chainId = originalChainId_;
    info.publicState = head->publicState;
  }));
  ChainRouting syncing{{originalChainId_, ChainVer{11}}, routing_->chains.at(originalChainId_).targets};
  syncing.targets.back().publicState = flat::PublicTargetState::SYNCING;

  auto &map = components_->targetMap;
  ASSERT_EQ(target()->localState, flat::LocalTargetState::OFFLINE);
  ASSERT_ERROR(map.updateChainRouting(syncing), StorageClientCode::kRoutingError);
  ASSERT_EQ(target()->publicState, flat::PublicTargetState::OFFLINE);
  worker_->reloadOfflineTargets();
  ASSERT_EQ(target()->storageTarget, nullptr);

  oldTarget.reset();
  worker_->reloadOfflineTargets();
  ASSERT_NE(target()->storageTarget, nullptr);
  ASSERT_EQ(target()->localState, flat::LocalTargetState::ONLINE);
  ASSERT_EQ(target()->vChainId, VersionedChainId{});
  for (const auto version : {ChainVer{9}, ChainVer{10}}) {
    auto stale = syncing;
    stale.vChainId.chainVer = version;
    ASSERT_ERROR(map.updateChainRouting(stale), StorageClientCode::kRoutingError);
    ASSERT_EQ(target()->publicState, flat::PublicTargetState::OFFLINE);
    ASSERT_EQ(target()->vChainId, VersionedChainId{});
  }

  ASSERT_OK(map.updateChainRouting(syncing));
  ASSERT_OK(map.getByChainId(syncing.vChainId));
  EXPECT_EQ(target()->publicState, flat::PublicTargetState::SYNCING);
  EXPECT_EQ(target()->localState, flat::LocalTargetState::ONLINE);
}

}  // namespace
}  // namespace hf3fs::storage
