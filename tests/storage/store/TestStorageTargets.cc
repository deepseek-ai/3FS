#include <algorithm>
#include <array>
#include <boost/filesystem/operations.hpp>
#include <cstdint>
#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/TestUtil.h>
#include <string_view>

#include "common/monitor/Monitor.h"
#include "common/serde/Serde.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/SysResource.h"
#include "storage/store/StorageTargets.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage {
namespace {

int64_t importantEventCount(const std::vector<monitor::Sample> &samples,
                            std::string_view type,
                            std::string_view reason = {}) {
  int64_t count = 0;
  for (const auto &sample : samples) {
    if (sample.name != "storage.important_event" || !sample.isNumber()) {
      continue;
    }
    auto tags = sample.tags.asMap();
    if (tags["instance"] == type && (reason.empty() || tags["tag"] == reason)) {
      count += sample.number();
    }
  }
  return count;
}

TEST(TestStorageTargets, Normal) {
  folly::test::TemporaryDirectory tmpPath;

  StorageTargets::Config config;
  config.set_target_num_per_path(4);
  config.set_target_paths({tmpPath.path()});
  config.set_allow_disk_without_uuid(true);

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    ASSERT_FALSE(targetMap.snapshot()->getTarget(TargetId{1}));
    ASSERT_FALSE(targetMap.snapshot()->getTarget(TargetId{5}));

    StorageTargets::CreateConfig createConfig;
    createConfig.set_allow_disk_without_uuid(true);
    createConfig.set_target_ids({1, 2, 3, 4});
    ASSERT_OK(targets.create(createConfig));
    ASSERT_OK(targetMap.snapshot()->getTarget(TargetId{1}));
    ASSERT_FALSE(targetMap.snapshot()->getTarget(TargetId{5}));
  }

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    ASSERT_FALSE(targetMap.snapshot()->getTarget(TargetId{1}));
    ASSERT_FALSE(targetMap.snapshot()->getTarget(TargetId{5}));

    CPUExecutorGroup executor(8, "");
    ASSERT_OK(targets.load(executor));
    ASSERT_OK(targetMap.snapshot()->getTarget(TargetId{1}));
    ASSERT_FALSE(targetMap.snapshot()->getTarget(TargetId{5}));

    auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
    std::vector<monitor::Sample> samples;
    collector.collectAll(0, samples, false);
    samples.clear();

    ASSERT_OK(targetMap.offlineTargets(tmpPath.path()));
    auto target = targetMap.snapshot()->getTarget(TargetId{1});
    ASSERT_OK(target);
    ASSERT_TRUE((*target)->diskError);

    collector.collectAll(0, samples, false);
    EXPECT_EQ(importantEventCount(samples, "TargetOffline", "disk_error"), 4);
    samples.clear();

    ASSERT_OK(targetMap.offlineTargets(tmpPath.path()));
    ASSERT_OK(targetMap.offlineTarget(TargetId{1}));
    collector.collectAll(0, samples, false);
    EXPECT_EQ(importantEventCount(samples, "TargetOffline"), 0);
  }
}

TEST(TestStorageTargets, OfflineTargetsReleasesStorageTargetAndTracksWeakRef) {
  folly::test::TemporaryDirectory tmpPath;

  StorageTargets::Config config;
  config.set_target_num_per_path(1);
  config.set_target_paths({tmpPath.path()});
  config.set_allow_disk_without_uuid(true);

  StorageTargets::CreateConfig createConfig;
  createConfig.set_allow_disk_without_uuid(true);
  createConfig.set_target_ids({1});

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    ASSERT_OK(targets.create(createConfig));
    auto oldSnapshot = targetMap.snapshot();
    ASSERT_NE(oldSnapshot->getTarget(TargetId{1}).value()->storageTarget, nullptr);

    ASSERT_OK(targetMap.offlineTargets(tmpPath.path()));
    auto offline = targetMap.snapshot()->getTarget(TargetId{1});
    ASSERT_OK(offline);
    EXPECT_EQ((*offline)->localState, flat::LocalTargetState::OFFLINE);
    EXPECT_TRUE((*offline)->diskError);
    EXPECT_EQ((*offline)->storageTarget, nullptr);
    EXPECT_FALSE((*offline)->weakStorageTarget.expired());

    oldSnapshot.reset();
    EXPECT_TRUE(targetMap.snapshot()->getTarget(TargetId{1}).value()->weakStorageTarget.expired());
  }

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    CPUExecutorGroup executor(2, "offline-targets-stop");
    ASSERT_OK(targets.load(executor));
    auto oldSnapshot = targetMap.snapshot();
    ASSERT_NE(oldSnapshot->getTarget(TargetId{1}).value()->storageTarget, nullptr);

    ASSERT_OK(targetMap.offlineTargets(Path{}));
    auto offline = targetMap.snapshot()->getTarget(TargetId{1});
    ASSERT_OK(offline);
    EXPECT_EQ((*offline)->localState, flat::LocalTargetState::OFFLINE);
    EXPECT_TRUE((*offline)->offlineCausedByStop);
    EXPECT_EQ((*offline)->storageTarget, nullptr);
    EXPECT_FALSE((*offline)->weakStorageTarget.expired());

    oldSnapshot.reset();
    EXPECT_TRUE(targetMap.snapshot()->getTarget(TargetId{1}).value()->weakStorageTarget.expired());
  }
}

TEST(TestStorageTargets, TargetFormatCompatibility) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "TargetFormat");
  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  config.set_allow_disk_without_uuid(true);
  CreateTargetReq request;
  request.targetId = TargetId{7};
  request.chainId = ChainId{23};
  request.allowExistingTarget = false;
  request.useNewChunkEngine = false;  // Older clients can still send this value.
  const auto targetPath = tmpPath.path() / "7";
  const auto configPath = targetPath / kPhysicalConfigFileName;
  PhysicalConfig physical;
  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    ASSERT_OK(targets.init(executor));
    ASSERT_OK(targets.create(request));
    ASSERT_ERROR(targets.create(request), StorageCode::kStorageInitFailed);
    ASSERT_OK(serde::fromTomlFile(physical, configPath));
    ASSERT_TRUE(physical.only_chunk_engine);
    EXPECT_EQ(physical.prefix(), 23u);
  }

  // Older engine targets used the chain ID as the prefix and still carried C++ store settings.
  const auto oldConfig = fmt::format(R"(path = "{}"
target_id = 7
chain_id = 23
block_device_uuid = "{}"
allow_disk_without_uuid = true
allow_existing_targets = false
physical_file_count = 8
chunk_size_list = ["1MB"]
kv_store_type = "LevelDB"
kv_store_name = "meta"
has_sentinel = true
)",
                                     targetPath,
                                     physical.block_device_uuid);
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));
  ASSERT_ERROR(targets.create(request), StorageCode::kStorageInitFailed);
  request.allowExistingTarget = true;
  for (auto marker : {"", "only_chunk_engine = false\n"}) {
    SCOPED_TRACE(marker);
    const auto contents = oldConfig + marker;
    ASSERT_TRUE(folly::writeFile(contents, configPath.c_str()));
    ASSERT_ERROR(targets.loadTarget(targetPath), StorageCode::kStorageInitFailed);
    ASSERT_ERROR(targets.create(request), StorageCode::kStorageInitFailed);
    EXPECT_FALSE(targetMap.snapshot()->getTarget(request.targetId));
    std::string after;
    ASSERT_TRUE(folly::readFile(configPath.c_str(), after));
    EXPECT_EQ(after, contents);
  }

  ASSERT_TRUE(folly::writeFile(oldConfig + "only_chunk_engine = true\n", configPath.c_str()));
  ASSERT_OK(targets.create(request));
  auto target = targetMap.snapshot()->getTarget(request.targetId);
  ASSERT_OK(target);
  EXPECT_EQ((*target)->storageTarget->prefixId(), PrefixId{23});
  ASSERT_OK((*target)->storageTarget->setChainId(ChainId{42}, true));
  EXPECT_EQ((*target)->storageTarget->prefixId(), PrefixId{23});
  PhysicalConfig moved;
  ASSERT_OK(serde::fromTomlFile(moved, configPath));
  EXPECT_EQ(moved.chain_id, 42u);
  EXPECT_EQ(moved.engine_id, 23u);
}

TEST(TestStorageTargets, StandaloneMetaRocksdbPath) {
  folly::test::TemporaryDirectory tmpPath;
  auto dataPathA = tmpPath.path() / "data0";
  auto dataPathB = tmpPath.path() / "data1";
  auto metaRoot = tmpPath.path() / "meta_rocksdb";
  boost::filesystem::create_directories(dataPathA);
  boost::filesystem::create_directories(dataPathB);

  StorageTargets::Config config;
  config.set_target_num_per_path(2);
  config.set_target_paths({dataPathA, dataPathB});
  config.set_allow_disk_without_uuid(true);
  config.set_meta_rocksdb_path(metaRoot);

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);

    StorageTargets::CreateConfig createConfig;
    createConfig.set_allow_disk_without_uuid(true);
    createConfig.set_target_ids({1, 2, 3, 4});
    ASSERT_OK(targets.create(createConfig));
  }

  auto metaPathFor = [&metaRoot](const auto &targetPath) {
    auto path = targetPath.string();
    std::replace(path.begin(), path.end(), '/', '_');
    return metaRoot / path;
  };
  // meta rocksdb is placed at `{meta_rocksdb_path}/{target_path with '/' replaced by '_'}`,
  // not `{target_path}/engine/meta`.
  ASSERT_TRUE(boost::filesystem::exists(metaPathFor(dataPathA) / "CURRENT"));
  ASSERT_TRUE(boost::filesystem::exists(metaPathFor(dataPathB) / "CURRENT"));
  ASSERT_FALSE(boost::filesystem::exists(dataPathA / "engine" / "meta"));
  ASSERT_FALSE(boost::filesystem::exists(dataPathB / "engine" / "meta"));

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    CPUExecutorGroup executor(8, "");
    ASSERT_OK(targets.load(executor));
    ASSERT_OK(targetMap.snapshot()->getTarget(TargetId{1}));
    ASSERT_OK(targetMap.snapshot()->getTarget(TargetId{4}));
  }
}

class TestTargetRecovery : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_target_num_per_path(2);
    config_.set_target_paths({path_.path()});
    config_.set_allow_disk_without_uuid(true);
    targetMap_ = std::make_unique<AtomicallyTargetMap>();
    targets_ = std::make_unique<StorageTargets>(config_, *targetMap_);

    StorageTargets::CreateConfig createConfig;
    createConfig.set_allow_disk_without_uuid(true);
    createConfig.set_target_ids({1, 2});
    ASSERT_OK(targets_->create(createConfig));
    ASSERT_EQ(targets_->engines().size(), 1);
    ASSERT_NE(target(TargetId{1})->prefixId(), target(TargetId{2})->prefixId());
  }

  Result<Void> reopen() {
    targetMap_.reset();
    targets_.reset();
    targetMap_ = std::make_unique<AtomicallyTargetMap>();
    targets_ = std::make_unique<StorageTargets>(config_, *targetMap_);
    return targets_->load(executor_);
  }

  std::shared_ptr<StorageTarget> target(TargetId id) {
    return targetMap_->snapshot()->getTarget(id).value()->storageTarget;
  }

  std::shared_ptr<hf3fs::client::RoutingInfo> routing(
      uint32_t version,
      flat::PublicTargetState first,
      flat::PublicTargetState second = flat::PublicTargetState::INVALID) {
    auto raw = std::make_shared<flat::RoutingInfo>();
    raw->routingInfoVersion = flat::RoutingInfoVersion{version};
    const std::array states{first, second};
    for (uint32_t i = 0; i < states.size(); ++i) {
      if (states[i] == flat::PublicTargetState::INVALID) continue;
      const TargetId targetId{i + 1};
      const ChainId chainId{i + 1};
      auto &chain = raw->chains[chainId];
      chain.chainId = chainId;
      chain.chainVersion = ChainVer{version};
      auto &chainTarget = chain.targets.emplace_back();
      chainTarget.targetId = targetId;
      chainTarget.publicState = states[i];
      auto &info = raw->targets[targetId];
      info.targetId = targetId;
      info.chainId = chainId;
      info.publicState = states[i];
    }
    return std::make_shared<hf3fs::client::RoutingInfo>(std::move(raw), SteadyClock::now());
  }

  void expectPending(TargetId targetId, std::vector<ChunkId> expected) {
    auto pending = target(targetId)->uncommitted();
    ASSERT_OK(pending);
    EXPECT_EQ(*pending, expected);
  }

  static constexpr std::string_view kPayload = "pending write";

  Result<Void> writePending(TargetId targetId, const ChunkId &chunkId) {
    const auto &engine = *targets_->engines().front();
    const auto prefix = target(targetId)->prefixId();
    std::string key(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
    key.append(chunkId.data());
    chunk_engine::UpdateReq req{};
    req.inline_chunk = true;
    req.without_checksum = true;
    req.data = reinterpret_cast<uint64_t>(kPayload.data());
    req.length = kPayload.size();
    req.update_ver = 1;
    req.chain_ver = 1;
    std::string error;
    auto writing = engine.update_raw_chunk(ChunkEngine::toSlice(key), req, error);
    if (!error.empty()) return makeError(StorageCode::kChunkWriteFailed, std::move(error));
    SCOPE_EXIT { engine.release_writing_chunk(writing); };
    const chunk_engine::WritingChunk *ptr = writing;
    chunk_engine::RocksDBMetrics metrics{};
    engine.persist_raw_chunks(rust::Slice<const chunk_engine::WritingChunk *const>{&ptr, 1}, true, metrics, error);
    if (!error.empty()) return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    return Void{};
  }

  void expectCommitted(TargetId targetId, const ChunkId &chunkId, ChainVer chainVer) {
    expectPending(targetId, {});
    auto recovered = target(targetId)->queryChunk(chunkId);
    ASSERT_OK(recovered);
    EXPECT_EQ(recovered->commitVer, ChunkVer{1});
    EXPECT_EQ(recovered->chainVer, chainVer);
    EXPECT_EQ(recovered->inlineData, kPayload);
  }

  folly::test::TemporaryDirectory path_;
  StorageTargets::Config config_;
  CPUExecutorGroup executor_{2, "recovery-test"};
  std::unique_ptr<AtomicallyTargetMap> targetMap_;
  std::unique_ptr<StorageTargets> targets_;
};

TEST_F(TestTargetRecovery, OnlyLastServingCommitsOnEnteringAReadyState) {
  const TargetId offline{1};
  const TargetId lastServing{2};
  const ChunkId offlineChunk{1, 1};
  ASSERT_OK(writePending(offline, offlineChunk));
  for (auto state :
       {flat::PublicTargetState::SERVING, flat::PublicTargetState::SYNCING, flat::PublicTargetState::WAITING}) {
    SCOPED_TRACE(static_cast<int>(state));
    const ChunkId lastServingChunk{2, static_cast<uint64_t>(state)};
    ASSERT_OK(writePending(lastServing, lastServingChunk));
    ASSERT_OK(reopen());
    ASSERT_OK(
        targetMap_->updateRouting(routing(1, flat::PublicTargetState::OFFLINE, flat::PublicTargetState::LASTSRV)));
    expectPending(offline, {offlineChunk});
    expectPending(lastServing, {lastServingChunk});
    for (auto chainId : {ChainId{1}, ChainId{2}}) {
      ASSERT_ERROR(targetMap_->getByChainId(VersionedChainId{chainId, ChainVer{1}}), StorageCode::kTargetStateInvalid);
    }

    ASSERT_OK(targetMap_->updateRouting(routing(2, state, state)));
    expectPending(offline, {offlineChunk});
    ASSERT_ERROR(target(offline)->queryChunk(offlineChunk), StorageCode::kChunkMetadataNotFound);
    expectCommitted(lastServing, lastServingChunk, ChainVer{2});
    for (auto chainId : {ChainId{1}, ChainId{2}}) {
      ASSERT_OK(targetMap_->getByChainId(VersionedChainId{chainId, ChainVer{2}}));
    }
  }
}

TEST_F(TestTargetRecovery, MissingRoutingPreservesLastServingAuthorityButOfflineClearsIt) {
  const TargetId missing{1};
  const TargetId offline{2};
  const ChunkId chunkId{2, 6};
  ASSERT_OK(writePending(missing, chunkId));
  ASSERT_OK(writePending(offline, chunkId));
  ASSERT_OK(reopen());

  ASSERT_OK(targetMap_->updateRouting(routing(1, flat::PublicTargetState::LASTSRV, flat::PublicTargetState::LASTSRV)));
  auto missingChains = routing(2, flat::PublicTargetState::INVALID, flat::PublicTargetState::OFFLINE);
  missingChains->raw()->chains.clear();
  ASSERT_OK(targetMap_->updateRouting(missingChains));
  EXPECT_EQ(targetMap_->snapshot()->getTarget(missing).value()->publicState, flat::PublicTargetState::LASTSRV);
  EXPECT_EQ(targetMap_->snapshot()->getTarget(offline).value()->publicState, flat::PublicTargetState::OFFLINE);
  expectPending(missing, {chunkId});
  expectPending(offline, {chunkId});

  auto targetOnlyServing = routing(3, flat::PublicTargetState::SERVING, flat::PublicTargetState::SERVING);
  targetOnlyServing->raw()->chains.clear();
  ASSERT_OK(targetMap_->updateRouting(targetOnlyServing));
  EXPECT_EQ(targetMap_->snapshot()->getTarget(missing).value()->publicState, flat::PublicTargetState::LASTSRV);
  EXPECT_EQ(targetMap_->snapshot()->getTarget(offline).value()->publicState, flat::PublicTargetState::OFFLINE);
  expectPending(missing, {chunkId});
  expectPending(offline, {chunkId});
  ASSERT_OK(targetMap_->updateRouting(routing(4, flat::PublicTargetState::SERVING, flat::PublicTargetState::SERVING)));

  expectCommitted(missing, chunkId, ChainVer{4});
  expectPending(offline, {chunkId});
  ASSERT_ERROR(target(offline)->queryChunk(chunkId), StorageCode::kChunkMetadataNotFound);
}

TEST_F(TestTargetRecovery, MissingRoutingBetweenReadySnapshotsPreservesNewWrites) {
  const TargetId targetId{1};
  const ChunkId chunkId{2, 7};
  ASSERT_OK(targetMap_->updateRouting(routing(1, flat::PublicTargetState::SERVING)));
  ASSERT_OK(writePending(targetId, chunkId));

  ASSERT_OK(targetMap_->updateRouting(routing(2, flat::PublicTargetState::INVALID)));
  EXPECT_EQ(targetMap_->snapshot()->getTarget(targetId).value()->publicState, flat::PublicTargetState::SERVING);
  ASSERT_ERROR(targetMap_->getByChainId(VersionedChainId{ChainId{1}, ChainVer{2}}), StorageClientCode::kRoutingError);
  expectPending(targetId, {chunkId});

  ASSERT_OK(targetMap_->updateRouting(routing(3, flat::PublicTargetState::SERVING)));
  ASSERT_OK(targetMap_->getByChainId(VersionedChainId{ChainId{1}, ChainVer{3}}));
  expectPending(targetId, {chunkId});
}

TEST_F(TestTargetRecovery, SyncingTargetMustDrainBeforeOfflineReload) {
  const TargetId targetId{1};
  const ChunkId chunkId{2, 8};
  ASSERT_OK(targetMap_->updateRouting(routing(1, flat::PublicTargetState::SYNCING)));
  ASSERT_EQ(targetMap_->snapshot()->getTarget(targetId).value()->localState, flat::LocalTargetState::ONLINE);
  ASSERT_OK(writePending(targetId, chunkId));
  const auto path = target(targetId)->path();
  const auto generation = target(targetId)->generationId();
  auto oldSnapshot = targetMap_->snapshot();

  ASSERT_OK(targetMap_->updateRouting(routing(2, flat::PublicTargetState::OFFLINE)));
  auto offline = targetMap_->snapshot()->getTarget(targetId).value();
  ASSERT_EQ(offline->localState, flat::LocalTargetState::OFFLINE);
  ASSERT_EQ(offline->storageTarget, nullptr);
  ASSERT_FALSE(offline->weakStorageTarget.expired());
  ASSERT_ERROR(targets_->loadTarget(path), StorageCode::kTargetStateInvalid);

  oldSnapshot.reset();
  ASSERT_TRUE(targetMap_->snapshot()->getTarget(targetId).value()->weakStorageTarget.expired());
  ASSERT_OK(targets_->loadTarget(path));
  ASSERT_NE(target(targetId)->generationId(), generation);
  expectPending(targetId, {chunkId});
  ASSERT_OK(targetMap_->updateRouting(routing(3, flat::PublicTargetState::SYNCING)));
  expectPending(targetId, {chunkId});
  ASSERT_ERROR(target(targetId)->queryChunk(chunkId), StorageCode::kChunkMetadataNotFound);
  ASSERT_OK(targetMap_->getByChainId(VersionedChainId{ChainId{1}, ChainVer{3}}));
}

TEST_F(TestTargetRecovery, ReloadWaitsForPreviousTargetInstanceToDrain) {
  const TargetId targetId{1};
  const ChunkId chunkId{2, 4};
  ASSERT_OK(targetMap_->updateRouting(routing(1, flat::PublicTargetState::SERVING)));
  ASSERT_OK(writePending(targetId, chunkId));
  const auto path = target(targetId)->path();
  auto oldSnapshot = targetMap_->snapshot();

  ASSERT_OK(targetMap_->offlineTarget(targetId));
  ASSERT_OK(targetMap_->updateRouting(routing(2, flat::PublicTargetState::OFFLINE)));
  auto offline = targetMap_->snapshot()->getTarget(targetId).value();
  ASSERT_EQ(offline->storageTarget, nullptr);
  ASSERT_FALSE(offline->weakStorageTarget.expired());
  ASSERT_ERROR(targets_->loadTarget(path), StorageCode::kTargetStateInvalid);

  oldSnapshot.reset();
  ASSERT_TRUE(targetMap_->snapshot()->getTarget(targetId).value()->weakStorageTarget.expired());
  ASSERT_OK(targets_->loadTarget(path));
  expectPending(targetId, {chunkId});
  ASSERT_OK(targetMap_->updateRouting(routing(3, flat::PublicTargetState::SERVING)));
  expectPending(targetId, {chunkId});
  ASSERT_ERROR(target(targetId)->queryChunk(chunkId), StorageCode::kChunkMetadataNotFound);
}

TEST_F(TestTargetRecovery, ReloadPreservesLastServingRecoveryDecision) {
  const TargetId targetId{1};
  const ChunkId chunkId{2, 5};
  ASSERT_OK(targetMap_->updateRouting(routing(1, flat::PublicTargetState::SERVING)));
  ASSERT_OK(writePending(targetId, chunkId));
  const auto path = target(targetId)->path();
  const auto generation = target(targetId)->generationId();

  ASSERT_OK(targetMap_->updateRouting(routing(2, flat::PublicTargetState::LASTSRV)));
  ASSERT_TRUE(targetMap_->snapshot()->getTarget(targetId).value()->weakStorageTarget.expired());
  ASSERT_OK(targets_->loadTarget(path));
  ASSERT_NE(target(targetId)->generationId(), generation);
  ASSERT_EQ(targetMap_->snapshot()->getTarget(targetId).value()->publicState, flat::PublicTargetState::LASTSRV);
  expectPending(targetId, {chunkId});

  // No intermediate LASTSRV refresh is needed after loading the replacement instance.
  ASSERT_OK(targetMap_->updateRouting(routing(3, flat::PublicTargetState::SERVING)));
  expectCommitted(targetId, chunkId, ChainVer{3});
}

}  // namespace
}  // namespace hf3fs::storage
