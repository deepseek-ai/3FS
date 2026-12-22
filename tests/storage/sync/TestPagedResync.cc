#include <algorithm>
#include <array>
#include <atomic>
#include <folly/ScopeGuard.h>
#include <functional>
#include <future>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <unistd.h>

#include "client/storage/TargetSelection.h"
#include "common/monitor/Monitor.h"
#include "storage/store/ChunkEngine.h"
#include "storage/sync/ResyncWorker.h"
#include "storage/update/UpdateJob.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

class ManualResyncWorker : public ResyncWorker {
 public:
  using ResyncWorker::handleSync;
  using ResyncWorker::ResyncWorker;
};

class TestPagedResync : public UnitTestFabric, public ::testing::Test {
 protected:
  explicit TestPagedResync(uint32_t numChains = 1, uint32_t chunkSize = 128_KB)
      : UnitTestFabric(SystemSetupConfig{chunkSize,
                                         numChains,
                                         2 /* numReplicas */,
                                         2 /* numStorageNodes */,
                                         {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    // Stop both background implementations before making the replicas differ. The tests run the real resync
    // coroutine explicitly, so no background task can consume a page or finish the target first.
    for (auto &server : storageServers_) {
      auto &components = StorageServerHelper::components(*server);
      ASSERT_TRUE(components.config.sync_worker().enable_paged_sync());
      ASSERT_OK(components.resyncWorker.stopAndJoin());
      ASSERT_OK(components.verifyWorker.stopAndJoin());
    }
    for (auto &config : serverConfigs_) {
      config.reliable_forwarding().set_retry_total_time(5_s);
    }
    config_.set_enable_paged_sync(true);
    ASSERT_TRUE(config_.set_metadata_page_size(1));
    ASSERT_TRUE(config_.set_batch_size(2));
  }

  void TearDown() override { tearDownStorageSystem(); }

  TargetPtr target(size_t node) {
    return TargetMapHelper::targetMap(*storageServers_.at(node))
        .getByChainId(VersionedChainId{firstChainId_}, true)
        .value();
  }

  // Prepare independent replica states through the same engine bridge used by the write worker. Letting a
  // persisted holder go out of scope without committing reproduces an interrupted request's writing-list entry.
  void put(size_t node,
           uint64_t id,
           uint8_t value,
           ChainVer chainVer = ChainVer{1},
           ChunkVer chunkVer = ChunkVer{1},
           bool commit = true,
           UpdateType type = UpdateType::WRITE) {
    put(node, ChunkId{1, id}, value, chainVer, chunkVer, commit, type);
  }

  void put(size_t node,
           const ChunkId &id,
           uint8_t value,
           ChainVer chainVer = ChainVer{1},
           ChunkVer chunkVer = ChunkVer{1},
           bool commit = true,
           UpdateType type = UpdateType::WRITE) {
    auto t = target(node);
    auto &engines = StorageTargetsHelper::storageTargets(*storageServers_.at(node)).engines();
    auto &engine = const_cast<chunk_engine::Engine &>(*engines.at(t->storageTarget->diskIndex()));
    std::vector<uint8_t> data(kDataSize, value);
    UpdateIO io;
    io.key = GlobalKey{t->vChainId, id};
    io.updateType = type;
    io.updateVer = chunkVer;
    io.chunkSize = setupConfig_.chunk_size();
    io.length = type == UpdateType::WRITE ? data.size() : 0;
    UpdateOptions options;
    options.isSyncing = true;
    options.commitChainVer = chainVer;
    CommitContext commitCtx;
    ServiceRequestContext requestCtx{"paged-resync-test"};
    UpdateJob updateJob(requestCtx, io, commitCtx, options, t->storageTarget);
    updateJob.state().data = type == UpdateType::WRITE ? data.data() : nullptr;
    const auto &storeConfig = serverConfigs_.at(node).targets().storage_target();
    ASSERT_OK(ChunkEngine::update(engine, updateJob, t->prefixId, storeConfig));

    UpdateJob finishJob(requestCtx,
                        commitCtx,
                        options,
                        t->storageTarget,
                        commit ? UpdateJob::MetadataOp::Commit : UpdateJob::MetadataOp::Persist);
    auto job = &finishJob;
    ChunkEngine::batchPersistAndCommit(engine, std::span(&job, 1), true);
    ASSERT_OK(finishJob.result().lengthInfo);
  }

  void beginSync(ChainVer version = ChainVer{3}) {
    ASSERT_TRUE(updateRoutingInfo([&](auto &routing) {
      auto &chain = routing.chains.at(firstChainId_);
      chain.chainVersion = version;
      auto &destination = chain.targets.back();
      destination.publicState = flat::PublicTargetState::SYNCING;
      routing.targets.at(destination.targetId).publicState = flat::PublicTargetState::SYNCING;
    }));
    // A real returning target is ONLINE after reload. Set that state directly to preserve the deliberately
    // abandoned writing records and avoid an unrelated offline/reload cycle in these tests.
    TargetMapHelper::setLocalTargetState(*storageServers_.back(), flat::LocalTargetState::ONLINE);
    ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.back(), flat::LocalTargetState::ONLINE));
  }

  Result<Void> runSync(ChainVer version = ChainVer{3}) {
    ManualResyncWorker worker(config_, StorageServerHelper::components(*storageServers_.front()));
    return folly::coro::blockingWait(
        worker.handleSync(VersionedChainId{firstChainId_, version}).scheduleOn(&requestExe_));
  }

  void expectDestination(const std::map<uint64_t, uint8_t> &expected, const std::vector<uint64_t> &removed = {}) {
    std::map<ChunkId, uint8_t> chunks;
    for (const auto &[id, value] : expected) {
      chunks.emplace(ChunkId{1, id}, value);
    }
    std::vector<ChunkId> removedChunks;
    for (auto id : removed) {
      removedChunks.emplace_back(1, id);
    }
    expectDestinationChunks(chunks, removedChunks);
  }

  void expectDestinationChunks(const std::map<ChunkId, uint8_t> &expected, const std::vector<ChunkId> &removed = {}) {
    ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.back(), flat::LocalTargetState::UPTODATE));
    auto destination = target(1);
    auto uncommitted = destination->storageTarget->uncommitted();
    ASSERT_OK(uncommitted);
    ASSERT_TRUE(uncommitted->empty());
    ChunkMetaVector metas;
    ASSERT_OK(destination->storageTarget->getAllMetadata(metas));
    ASSERT_EQ(metas.size(), expected.size());
    for (const auto &[id, value] : expected) {
      auto meta = destination->storageTarget->queryChunk(id);
      ASSERT_OK(meta);
      ASSERT_EQ(meta->chunkState, ChunkState::COMMIT);
      ASSERT_EQ(meta->updateVer, meta->commitVer);
      ASSERT_EQ(meta->size, kDataSize);
    }
    for (const auto &id : removed) {
      ASSERT_ERROR(destination->storageTarget->queryChunk(id), StorageCode::kChunkMetadataNotFound);
    }

    // Read through the client from the repaired tail, including the actual payload forwarded by resync.
    ASSERT_NO_FATAL_FAILURE(markDestinationServing());
    client::ReadOptions options;
    options.targetSelection().set_mode(client::TargetSelectionMode::TailTarget);
    for (const auto &[id, value] : expected) {
      SCOPED_TRACE(id.describe());
      std::vector<uint8_t> data(kDataSize);
      auto result = readFromChunk(firstChainId_, id, data, 0, data.size(), options);
      ASSERT_OK(result.lengthInfo);
      ASSERT_EQ(*result.lengthInfo, data.size());
      ASSERT_TRUE(
          std::all_of(data.begin(), data.end(), [expectedByte = value](uint8_t byte) { return byte == expectedByte; }));
    }
  }

  void markDestinationServing() {
    ASSERT_TRUE(updateRoutingInfo([&](auto &routing) {
      auto &chain = routing.chains.at(firstChainId_);
      ++chain.chainVersion.toUnderType();
      auto &destination = chain.targets.back();
      destination.publicState = flat::PublicTargetState::SERVING;
      routing.targets.at(destination.targetId).publicState = flat::PublicTargetState::SERVING;
    }));
  }

  ::testing::AssertionResult waitForRemaining(int64_t expectedCount) {
    const auto instance = fmt::format("{}-{}", firstChainId_, ChainVer{3});
    int64_t observed = 0;
    const auto deadline = RelativeTime::now() + 10_s;
    do {
      // ValueRecorder omits zero values and appends host/pod tags when collecting.
      observed = 0;
      std::vector<monitor::Sample> samples;
      monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
      for (const auto &sample : samples) {
        const auto instanceTag = sample.tags.find("instance");
        if (sample.name == "storage.syncing.remaining_chunks_count" && instanceTag != sample.tags.end() &&
            instanceTag->second == instance && sample.isNumber()) {
          observed = sample.number();
        }
      }
      if (observed == expectedCount) {
        return ::testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(10_ms);
    } while (RelativeTime::now() < deadline);
    return ::testing::AssertionFailure() << "expected remaining chunks " << expectedCount << ", observed " << observed;
  }

  static constexpr uint32_t kDataSize = 16_KB;
  ResyncWorker::Config config_;
};

TEST_F(TestPagedResync, SparseDestinationRequiresSourceSubpagesAndTailCoverage) {
  std::map<uint64_t, uint8_t> expected;
  for (uint64_t id = 1; id <= 9; ++id) {
    if (id == 5) {
      continue;
    }
    expected[id] = id;
    ASSERT_NO_FATAL_FAILURE(put(0, id, id, ChainVer{2}));
  }
  // The destination's [8, 5) interval has many more source records than a page. Destination-only chunks at
  // the head and in the middle require REMOVE, and source-only id 1 must be included in the final interval.
  for (auto id : {2, 8}) {
    ASSERT_NO_FATAL_FAILURE(put(1, id, 0xff));
  }
  for (auto id : {5, 10}) {
    ASSERT_NO_FATAL_FAILURE(put(1, id, 0xee));
  }

  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  ASSERT_NO_FATAL_FAILURE(expectDestination(expected, {5, 10}));
}

class TestPagedResyncUidAdmission : public TestPagedResync {
 protected:
  void SetUp() override {
    serverConfigs_.resize(setupConfig_.num_storage_nodes());
    serverConfigs_.back().coroutines_pool_update().uid_qos().set_enabled(true);
    TestPagedResync::SetUp();
  }
};

TEST_F(TestPagedResyncUidAdmission, RetriesUidAdmissionRejectionWithinRepairBatch) {
  ASSERT_TRUE(config_.set_metadata_page_size(16));
  const std::map<uint64_t, uint8_t> expected{{1, 0x11}, {2, 0x22}};
  for (const auto &[id, value] : expected) {
    ASSERT_NO_FATAL_FAILURE(put(0, id, value));
  }
  ASSERT_NO_FATAL_FAILURE(beginSync());

  auto &pool = serverConfigs_.back().coroutines_pool_update();
  ASSERT_OK(pool.atomicallyUpdate(std::string_view{
      fmt::format("coroutines_num = 2\n[[uid_qos.rules]]\nuids = [{}]\ncoroutine_ratio = 0.5\nqueue_ratio = 0.0",
                  kResyncWorkerUid.toUnderType())}));
  serverConfigs_.front().reliable_forwarding().set_retry_first_wait(2_s);
  auto destination = target(1)->storageTarget;
  auto locks = folly::coro::blockingWait(
      destination->lockChunks(std::set<ChunkId>{ChunkId{1, 1}, ChunkId{1, 2}}, "hold resync update RPC slot"));

  auto sawRejection = [&] {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    return std::any_of(samples.begin(), samples.end(), [](const auto &sample) {
      const auto instance = sample.tags.find("instance");
      return sample.name == "common.rpc.keyed_queue.refused" && instance != sample.tags.end() &&
             instance->second == "uid_full" && sample.isNumber() && sample.number() > 0;
    });
  };
  // Drain any previous samples before starting this worker.
  (void)sawRejection();
  auto syncing = std::async(std::launch::async, [&] { return runSync(); });
  auto releaseLocks = folly::makeGuard([&] { locks.second.clear(); });

  // One repair holds the UID slot while waiting on its lock. Its peer receives kRequestRefused and retries.
  const auto deadline = RelativeTime::now() + 5_s;
  while (!sawRejection()) {
    ASSERT_TRUE(RelativeTime::now() < deadline) << "expected a resync UID admission rejection";
    std::this_thread::sleep_for(10_ms);
  }
  locks.second.clear();
  ASSERT_OK(syncing.get());
  ASSERT_NO_FATAL_FAILURE(expectDestination(expected));
}

class TestFragmentedPagedResync : public TestPagedResync {
 protected:
  TestFragmentedPagedResync()
      : TestPagedResync(1, 1_MB) {}
};

class TestFairDispatchSyncForward : public TestFragmentedPagedResync {
 protected:
  void SetUp() override {
    serverConfigs_.resize(2);
    auto &qos = serverConfigs_.front().storage().user_qos();
    ASSERT_OK(qos.atomicallyUpdate(std::string_view{R"(
      low_fair_queue_depth = 1
      low_max_wait_time = "0s"

      [[disk_rules]]
      read_iops_per_disk = 1000
      write_iops_per_disk = 1000
    )"},
                                   /*isHotUpdate=*/false));
    TestFragmentedPagedResync::SetUp();
  }
};

TEST_F(TestFairDispatchSyncForward, PartialWriteCanReadForItsSyncingSuccessor) {
  const ChunkId id{1, 4};
  std::vector<uint8_t> data(64_KB, 0x45);
  ASSERT_OK(writeToChunk(firstChainId_, id, data).lengthInfo);
  ASSERT_NO_FATAL_FAILURE(beginSync());

  // Forwarding needs the entire prepared chunk, including its old prefix, on a disk with one dispatch slot.
  auto registered = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(registered);
  auto append = storageClient_->createWriteIO(firstChainId_,
                                              id,
                                              data.size(),
                                              data.size(),
                                              setupConfig_.chunk_size(),
                                              data.data(),
                                              &*registered);
  append.failFastIfBandwidthThrottled = true;
  folly::coro::blockingWait(storageClient_->write(append, flat::UserInfo{}));
  ASSERT_OK(append.result.lengthInfo);
  auto tail = target(1)->storageTarget->queryChunk(id);
  ASSERT_OK(tail);
  EXPECT_EQ(tail->size, 2 * data.size());
}

TEST_F(TestFragmentedPagedResync, RepairsAllExtentsPastTheFirstSlot) {
  const ChunkId id{1, 1};
  std::vector<uint8_t> expected(768_KB + 13, 0xb2);
  std::fill_n(expected.begin(), 64_KB, 0xa1);
  auto data = std::span(expected);
  ASSERT_OK(writeToChunk(firstChainId_, id, data.first(64_KB)).lengthInfo);
  ASSERT_OK(writeToChunk(firstChainId_, id, data.subspan(64_KB), 64_KB).lengthInfo);
  auto sourceTarget = target(0);
  auto source = sourceTarget->storageTarget->queryChunk(id);
  ASSERT_OK(source);
  ASSERT_EQ(source->size, expected.size());
  EXPECT_EQ(source->innerFileId.chunkSize, 13 * kFragmentSize);
  {
    ReadIO read;
    read.key = GlobalKey{sourceTarget->vChainId, id};
    read.length = expected.size();
    IOResult result;
    BatchReadJob batch(read, sourceTarget->storageTarget.get(), result, ChecksumType::CRC32C);
    auto job = &batch.front();
    sourceTarget->storageTarget->aioPrepareBatchRead(std::span(&job, 1));
    ASSERT_OK(job->state().preparedResult);
    ASSERT_EQ(job->state().chunkHolder.chunk()->read_extents().size(), 13u);
  }

  ASSERT_NO_FATAL_FAILURE(put(1, id, 0, ChainVer{2}, ChunkVer{3}, true, UpdateType::REMOVE));
  ASSERT_ERROR(target(1)->storageTarget->queryChunk(id), StorageCode::kChunkMetadataNotFound);
  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.back(), flat::LocalTargetState::UPTODATE));
  ASSERT_NO_FATAL_FAILURE(markDestinationServing());

  client::ReadOptions options;
  options.targetSelection().set_mode(client::TargetSelectionMode::TailTarget);
  std::vector<uint8_t> actual(expected.size());
  auto read = readFromChunk(firstChainId_, id, actual, 0, actual.size(), options);
  ASSERT_OK(read.lengthInfo);
  ASSERT_EQ(*read.lengthInfo, expected.size());
  EXPECT_EQ(actual, expected);
}

TEST_F(TestFragmentedPagedResync, SyncingShortOverwritePreservesTheExistingSuffix) {
  const ChunkId id{1, 3};
  constexpr uint32_t prefixSize = 64_KB;
  std::vector<uint8_t> expected(768_KB + 13, 0x7e);
  auto bytes = std::span(expected);
  ASSERT_OK(writeToChunk(firstChainId_, id, bytes.first(prefixSize)).lengthInfo);
  ASSERT_OK(writeToChunk(firstChainId_, id, bytes.subspan(prefixSize), prefixSize).lengthInfo);
  ASSERT_NO_FATAL_FAILURE(beginSync());

  // The request fills its advertised size, while the prepared version also retains the old suffix.
  std::fill_n(expected.begin(), prefixSize, 0xb3);
  auto registered = storageClient_->registerIOBuffer(expected.data(), prefixSize);
  ASSERT_OK(registered);
  auto overwrite =
      storageClient_->createWriteIO(firstChainId_, id, 0, prefixSize, prefixSize, expected.data(), &*registered);
  folly::coro::blockingWait(storageClient_->write(overwrite, flat::UserInfo{}));
  ASSERT_OK(overwrite.result.lengthInfo);

  auto tailMeta = target(1)->storageTarget->queryChunk(id);
  ASSERT_OK(tailMeta);
  ASSERT_EQ(tailMeta->size, expected.size());
  // Enable reads from the tail without letting background resync repair the data under test.
  TargetMapHelper::setLocalTargetState(*storageServers_.back(), flat::LocalTargetState::UPTODATE);
  ASSERT_NO_FATAL_FAILURE(markDestinationServing());
  client::ReadOptions options;
  options.targetSelection().set_mode(client::TargetSelectionMode::TailTarget);
  std::vector<uint8_t> actual(expected.size());
  auto read = readFromChunk(firstChainId_, id, actual, 0, actual.size(), options);
  ASSERT_OK(read.lengthInfo);
  ASSERT_EQ(*read.lengthInfo, expected.size());
  EXPECT_EQ(actual, expected);
}

TEST_F(TestFragmentedPagedResync, SyncingForwardsChargeEachReadExtent) {
  const ChunkId id{1, 2};
  std::vector<uint8_t> data(768_KB, 0x67);
  auto bytes = std::span(data);
  ASSERT_OK(writeToChunk(firstChainId_, id, bytes.first(64_KB)).lengthInfo);
  ASSERT_OK(writeToChunk(firstChainId_, id, bytes.subspan(64_KB), 64_KB).lengthInfo);
  ASSERT_NO_FATAL_FAILURE(beginSync());

  auto &qos = serverConfigs_.front().storage().user_qos();
  // writeToChunk passes an all-zero UserInfo, which the storage client replaces with its own
  // process uid, so that is the uid whose forwarded sync reads must be admitted as high priority.
  qos.set_high_priority_uids(std::set<uint32_t>{static_cast<uint32_t>(::getuid())});
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{R"(
    [[disk_rules]]
    read_iops_per_disk = 1
  )"}));
  qos.set_burst_seconds(10);
  qos.set_max_debt_seconds(120);
  qos.set_low_max_wait_time(Duration::zero());
  qos.set_low_guaranteed_iops_per_disk(0);

  // Each high-priority append forwards a full thirteen-extent read and charges
  // the low-priority bucket. Six single-IO charges would fit in the burst.
  for (uint32_t i = 0; i < 6; ++i) {
    ASSERT_OK(writeToChunk(firstChainId_, id, bytes.first(1), data.size() + i).lengthInfo);
  }
  auto registered = storageClient_->registerIOBuffer(data.data(), data.size());
  ASSERT_OK(registered);
  auto probe = storageClient_->createReadIO(firstChainId_, id, 0, 1, data.data(), &*registered);
  probe.failFastIfBandwidthThrottled = true;
  client::ReadOptions options;
  options.targetSelection().set_mode(client::TargetSelectionMode::HeadTarget);
  const flat::UserInfo lowPriority{flat::Uid(1000), flat::Gid(1), ""};
  folly::coro::blockingWait(storageClient_->read(probe, lowPriority, options));
  ASSERT_ERROR(probe.result.lengthInfo, StorageClientCode::kBandwidthThrottled);
}

TEST_F(TestPagedResync, EmptyCommittedDestinationStillRemovesWritingOnlyRecords) {
  std::map<uint64_t, uint8_t> expected{{2, 0x22}, {4, 0x44}, {6, 0x66}};
  for (const auto &[id, value] : expected) {
    ASSERT_NO_FATAL_FAILURE(put(0, id, value));
  }
  for (auto id : {1, 3, 7}) {
    ASSERT_NO_FATAL_FAILURE(put(1, id, 0xee, ChainVer{1}, ChunkVer{1}, false));
    ASSERT_ERROR(target(1)->storageTarget->queryChunk(ChunkId{1, uint64_t(id)}), StorageCode::kChunkMetadataNotFound);
  }
  auto writing = target(1)->storageTarget->uncommitted();
  ASSERT_OK(writing);
  ASSERT_EQ(writing->size(), 3);

  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  ASSERT_NO_FATAL_FAILURE(expectDestination(expected, {1, 3, 7}));
}

TEST_F(TestPagedResync, RemainingChunksReportsPageProgressAcrossRepairBatches) {
  ASSERT_TRUE(config_.set_metadata_page_size(16));
  std::map<uint64_t, uint8_t> expected{{1, 1}, {3, 3}, {4, 4}, {6, 6}, {8, 8}, {9, 9}};
  for (const auto &[id, value] : expected) {
    ASSERT_NO_FATAL_FAILURE(put(0, id, value));
  }
  for (auto id : {2, 4, 5, 7, 9}) {
    ASSERT_NO_FATAL_FAILURE(put(1, id, id));
  }
  ASSERT_NO_FATAL_FAILURE(beginSync());

  // The page contains four writes, three removals, and two unchanged chunks. Repairs follow descending ID
  // order: (8, 7), (6, 5), (3, 2), (1). Hold one source lock in each batch to make every progress value stable.
  const std::array<uint64_t, 4> blockedIds{8, 6, 3, 1};
  std::array<folly::coro::Baton, 4> batons;
  std::array<std::optional<CoLockManager<>::Guard>, 4> locks;
  auto source = target(0)->storageTarget;
  for (size_t i = 0; i < blockedIds.size(); ++i) {
    locks[i].emplace(source->lockChunk(batons[i], ChunkId{1, blockedIds[i]}, "paged-resync-progress-test"));
    ASSERT_TRUE(locks[i]->locked());
  }

  auto syncing = std::async(std::launch::async, [&] { return runSync(); });
  // Release locks before the future's destructor joins the resync thread, including on assertion failure.
  auto releaseLocks = folly::makeGuard([&] {
    for (auto &lock : locks) {
      lock.reset();
    }
  });
  for (size_t i = 0; i < locks.size(); ++i) {
    ASSERT_TRUE(waitForRemaining(7 - 2 * i));
    locks[i].reset();
  }
  ASSERT_OK(syncing.get());
  ASSERT_TRUE(waitForRemaining(0));
  ASSERT_NO_FATAL_FAILURE(expectDestination(expected, {2, 5, 7}));
}

TEST_F(TestPagedResync, RepairsAbortedOverwriteAndDeletionAcrossPages) {
  ASSERT_TRUE(config_.set_metadata_page_size(2));
  std::map<uint64_t, uint8_t> expected;
  for (uint64_t id = 1; id <= 5; ++id) {
    expected[id] = id;
    ASSERT_NO_FATAL_FAILURE(put(0, id, id));
    ASSERT_NO_FATAL_FAILURE(put(1, id, id));
  }
  ASSERT_NO_FATAL_FAILURE(put(1, 2, 0xee, ChainVer{1}, ChunkVer{2}, false));
  ASSERT_NO_FATAL_FAILURE(put(1, 4, 0, ChainVer{1}, ChunkVer{2}, false, UpdateType::REMOVE));
  ASSERT_NO_FATAL_FAILURE(put(1, 0, 0xff, ChainVer{1}, ChunkVer{1}, false));
  auto writing = target(1)->storageTarget->uncommitted();
  ASSERT_OK(writing);
  ASSERT_EQ(writing->size(), 3);

  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  ASSERT_NO_FATAL_FAILURE(expectDestination(expected, {0}));
}

TEST_F(TestPagedResync, SourceWritingVersionExplainsDestinationAlreadyCommitted) {
  // A downstream replica may commit the current-chain write before the source receives its reply and commits.
  // Comparing only the source's committed metadata would incorrectly report a higher destination chain version.
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x11, ChainVer{2}, ChunkVer{1}));
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x22, ChainVer{3}, ChunkVer{2}, false));
  ASSERT_NO_FATAL_FAILURE(put(1, 1, 0x22, ChainVer{3}, ChunkVer{2}));
  auto sourceCommitted = target(0)->storageTarget->queryChunk(ChunkId{1, 1});
  ASSERT_OK(sourceCommitted);
  ASSERT_EQ(sourceCommitted->chainVer, ChainVer{2});
  ASSERT_EQ(sourceCommitted->commitVer, ChunkVer{1});
  auto sourceWriting = target(0)->storageTarget->uncommitted();
  ASSERT_OK(sourceWriting);
  ASSERT_EQ(*sourceWriting, (std::vector<ChunkId>{ChunkId{1, 1}}));

  ASSERT_NO_FATAL_FAILURE(beginSync(ChainVer{3}));
  ASSERT_OK(runSync(ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(expectDestination({{1, 0x22}}));
  auto destinationMeta = target(1)->storageTarget->queryChunk(ChunkId{1, 1});
  ASSERT_OK(destinationMeta);
  ASSERT_EQ(destinationMeta->chainVer, ChainVer{3});
  ASSERT_EQ(destinationMeta->commitVer, ChunkVer{2});
}

// Expose the old methods on the wire so that a real syncScan RPC returns kInvalidMethodID.
SERDE_SERVICE_2(LegacyResyncSerde, StorageSerde, StorageSerde<>::kServiceID) {
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 2>{8, 9};
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 1>{12};
  SERDE_SERVICE_METHOD(syncStart, 8, SyncStartReq, TargetSyncInfo);
  SERDE_SERVICE_METHOD(syncDone, 9, SyncDoneReq, SyncDoneRsp);
  SERDE_SERVICE_METHOD(queryChunk, 12, QueryChunkReq, QueryChunkRsp);
};

class LegacyResyncService : public serde::ServiceWrapper<LegacyResyncService, LegacyResyncSerde> {
 public:
  explicit LegacyResyncService(StorageOperator &op)
      : storage_(op) {}

  CoTryTask<TargetSyncInfo> syncStart(serde::CallContext &ctx, const SyncStartReq &req) {
    ++snapshotCount;
    auto result = co_await storage_.syncStart(ctx, req);
    if (result && afterSnapshot) afterSnapshot();
    co_return result;
  }

  CoTryTask<SyncDoneRsp> syncDone(serde::CallContext &ctx, const SyncDoneReq &req) {
    return storage_.syncDone(req, &ctx);
  }

  CoTryTask<QueryChunkRsp> queryChunk(serde::CallContext &, const QueryChunkReq &req) {
    ++queryCount;
    auto result = co_await storage_.queryChunk(req);
    if (result && editReply) editReply(*result);
    co_return result;
  }

  std::atomic<unsigned> snapshotCount{0};
  std::atomic<unsigned> queryCount{0};
  std::function<void()> afterSnapshot;
  std::function<void(QueryChunkRsp &)> editReply;

 private:
  StorageOperator &storage_;
};

class TestLegacyResyncRecheck : public TestPagedResync {
 protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(TestPagedResync::SetUp());
    ASSERT_TRUE(config_.set_enable_rdma_pull(false));
    auto &destination = *storageServers_.back();
    legacy = std::make_shared<LegacyResyncService>(StorageServerHelper::components(destination).storageOperator);
    serverConfig_.set_groups_length(1);
    server_ = std::make_unique<net::Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->addSerdeService(legacy));
    ASSERT_OK(server_->start());
    ASSERT_TRUE(updateRoutingInfo([&](auto &routing) {
      routing.nodes.at(destination.appInfo().nodeId).app.serviceGroups = server_->getServiceGroupInfos();
    }));
  }

  void TearDown() override {
    server_.reset();
    TestPagedResync::TearDown();
  }

  std::shared_ptr<LegacyResyncService> legacy;

 private:
  net::Server::Config serverConfig_;
  std::unique_ptr<net::Server> server_;
};

TEST_F(TestLegacyResyncRecheck, PagedFallbackQueriesOnlyRecheckCandidates) {
  for (uint64_t id = 1; id <= 5; ++id) {
    ASSERT_NO_FATAL_FAILURE(put(0, id, 0x11, ChainVer{3}));
    ASSERT_NO_FATAL_FAILURE(put(1, id, 0x22, ChainVer{3}));
  }
  // This already-matching chunk needs neither a recheck nor a forward.
  ASSERT_NO_FATAL_FAILURE(put(0, 6, 0x11, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(put(1, 6, 0x11, ChainVer{3}));
  legacy->afterSnapshot = [&] {
    for (uint64_t id = 1; id <= 5; ++id) {
      ASSERT_NO_FATAL_FAILURE(put(1, id, 0x11, ChainVer{3}));
    }
  };
  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  EXPECT_EQ(legacy->snapshotCount.load(), 1u);
  EXPECT_EQ(legacy->queryCount.load(), 5u);
  EXPECT_EQ(target(1)->localState, flat::LocalTargetState::UPTODATE);
}

TEST_F(TestLegacyResyncRecheck, DisabledPagingChecksLiveMetadataAndPropagatesErrors) {
  ASSERT_TRUE(config_.set_enable_paged_sync(false));
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x11, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(put(1, 1, 0x22, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_ERROR(runSync(), StorageCode::kChecksumMismatch);

  legacy->editReply = [](auto &reply) { reply.meta = makeError(StorageCode::kChunkMetadataGetError); };
  ASSERT_ERROR(runSync(), StorageCode::kChunkMetadataGetError);

  // queryChunk accepts a chain ID alone. A miss on a different version cannot establish absence.
  legacy->editReply = [](auto &reply) {
    ++reply.target.vChainId.chainVer.toUnderType();
    reply.meta = makeError(StorageCode::kChunkMetadataNotFound);
  };
  ASSERT_ERROR(runSync(), StorageClientCode::kRoutingVersionMismatch);

  // Delete the committed replica and leave only a pending recreate after the full snapshot.
  legacy->editReply = {};
  legacy->afterSnapshot = [&] {
    ASSERT_NO_FATAL_FAILURE(put(1, 1, 0, ChainVer{3}, ChunkVer{2}, true, UpdateType::REMOVE));
    ASSERT_NO_FATAL_FAILURE(put(1, 1, 0x33, ChainVer{3}, ChunkVer{1}, false));
  };
  ASSERT_ERROR(runSync(), StorageCode::kSyncSendStartFailed);
  ASSERT_ERROR(target(1)->storageTarget->queryChunk(ChunkId{1, 1}), StorageCode::kChunkMetadataNotFound);
  auto writing = target(1)->storageTarget->uncommitted();
  ASSERT_OK(writing);
  EXPECT_EQ(*writing, (std::vector<ChunkId>{ChunkId{1, 1}}));
  EXPECT_EQ(legacy->queryCount.load(), 4u);
  EXPECT_EQ(target(1)->localState, flat::LocalTargetState::ONLINE);
}

TEST_F(TestLegacyResyncRecheck, EmptyIdFailsWithoutRepeatingSnapshot) {
  const ChunkId empty{std::string_view{}};
  ASSERT_NO_FATAL_FAILURE(put(0, empty, 0x11, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(put(1, empty, 0x22, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_ERROR(runSync(), StorageCode::kSyncSendStartFailed);
  EXPECT_EQ(legacy->snapshotCount.load(), 1u);
  EXPECT_EQ(legacy->queryCount.load(), 0u);
  EXPECT_EQ(target(1)->localState, flat::LocalTargetState::ONLINE);
}

TEST_F(TestPagedResync, RechecksEmptyAndPrefixIdsInBothEncodings) {
  const auto id = [](std::initializer_list<uint8_t> bytes) { return ChunkId(std::string(bytes.begin(), bytes.end())); };
  // Each prefix is immediately followed by its smallest extension in scan order.
  const std::vector<ChunkId> ids{id({}), id({0x80}), id({0x80, 0}), id({0x7f}), id({0x7f, 0xff})};
  for (const auto &chunk : ids) {
    ASSERT_NO_FATAL_FAILURE(put(0, chunk, 0x11, ChainVer{3}));
    ASSERT_NO_FATAL_FAILURE(put(1, chunk, 0x11, ChainVer{3}));
  }
  ASSERT_NO_FATAL_FAILURE(beginSync());
  for (const auto &chunk : ids) {
    SCOPED_TRACE(fmt::format("chunk {}", chunk));
    ASSERT_NO_FATAL_FAILURE(put(1, chunk, 0x22, ChainVer{3}));
    ASSERT_ERROR(runSync(), StorageCode::kChecksumMismatch);
    EXPECT_EQ(target(1)->localState, flat::LocalTargetState::ONLINE);
    ASSERT_NO_FATAL_FAILURE(put(1, chunk, 0x11, ChainVer{3}));
  }
  ASSERT_OK(runSync());
}

TEST_F(TestPagedResync, CommittedChecksumMismatchKeepsDestinationSyncing) {
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x11, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(put(1, 1, 0x22, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(beginSync());

  for (bool paged : {false, true}) {
    SCOPED_TRACE(paged ? "paged" : "legacy");
    ASSERT_TRUE(config_.set_enable_paged_sync(paged));
    ASSERT_TRUE(config_.set_enable_rdma_pull(!paged));
    ASSERT_ERROR(runSync(), StorageCode::kChecksumMismatch);
    ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.back(), flat::LocalTargetState::ONLINE));
    EXPECT_EQ(target(1)->publicState, flat::PublicTargetState::SYNCING);
  }
}

TEST_F(TestPagedResync, RecreatedChunkMatchesAfterRemotePageWasScanned) {
  ASSERT_NO_FATAL_FAILURE(put(0, 3, 0x33));
  ASSERT_NO_FATAL_FAILURE(beginSync());
  const ChunkId id{1, 1};
  std::vector<uint8_t> data(kDataSize, 0x11);
  ASSERT_OK(writeToChunk(firstChainId_, id, data).lengthInfo);
  auto original = target(1)->storageTarget->queryChunk(id);
  ASSERT_OK(original);
  ASSERT_EQ(original->chainVer, ChainVer{3});
  ASSERT_EQ(original->commitVer, ChunkVer{1});

  // The remote page contains chunk 1. The source scans in descending ID order, one chunk per
  // subpage. Pause its repair of chunk 3 before it can collect the second subpage containing chunk 1.
  folly::coro::Baton baton;
  std::optional lock(target(0)->storageTarget->lockChunk(baton, ChunkId{1, 3}, "hold first subpage repair"));
  ASSERT_TRUE(lock->locked());
  auto syncing = std::async(std::launch::async, [&] { return runSync(); });
  auto releaseLock = folly::makeGuard([&] { lock.reset(); });
  ASSERT_TRUE(waitForRemaining(1));

  auto remove = storageClient_->createRemoveOp(firstChainId_, id, ChunkId{1, 2}, 1);
  folly::coro::blockingWait(storageClient_->removeChunks(std::span(&remove, 1), flat::UserInfo{}));
  ASSERT_OK(remove.result.statusCode);
  ASSERT_EQ(remove.result.numChunksRemoved, 1);
  std::fill(data.begin(), data.end(), 0x22);
  ASSERT_OK(writeToChunk(firstChainId_, id, data).lengthInfo);
  auto recreated = target(0)->storageTarget->queryChunk(id);
  ASSERT_OK(recreated);
  ASSERT_EQ(recreated->chainVer, original->chainVer);
  ASSERT_EQ(recreated->commitVer, original->commitVer);
  ASSERT_NE(recreated->checksum(), original->checksum());

  lock.reset();
  ASSERT_OK(syncing.get());
  ASSERT_NO_FATAL_FAILURE(expectDestination({{1, 0x22}, {3, 0x33}}));
}

TEST_F(TestPagedResync, MixedEncodingPagesRepairAndRemoveWithSourceWritingOverlay) {
  const auto id = [](std::initializer_list<uint8_t> bytes) { return ChunkId(std::string(bytes.begin(), bytes.end())); };
  const auto first = id({0x80, 'a'});
  const auto extension = id({0x80, 'a', 0});
  const auto overlay = id({0x80, 'b'});
  const auto middle = id({0x80, 'c'});
  const auto nextMarker = id({0x81});
  const auto lastMarker = id({0xff});
  const auto lastExtension = id({0xff, 0});
  const auto legacyHigh = id({0x7f, 0xff});
  const auto legacyLow = id({0});
  const std::map<ChunkId, uint8_t> expected{{first, 0x11},
                                            {extension, 0x12},
                                            {overlay, 0x22},
                                            {middle, 0x13},
                                            {nextMarker, 0x31},
                                            {lastMarker, 0x41},
                                            {lastExtension, 0x42},
                                            {legacyHigh, 0x51},
                                            {legacyLow, 0x61}};
  for (const auto &[chunkId, value] : expected) {
    ASSERT_NO_FATAL_FAILURE(put(0, chunkId, chunkId == overlay ? 0x21 : value, ChainVer{2}));
  }

  // This current-chain write reached the destination before its source committed. The source page must
  // overlay the persisted writing version, otherwise the destination appears to have an impossible version.
  ASSERT_NO_FATAL_FAILURE(put(0, overlay, 0x22, ChainVer{3}, ChunkVer{2}, false));
  ASSERT_NO_FATAL_FAILURE(put(1, overlay, 0x22, ChainVer{3}, ChunkVer{2}));
  ASSERT_NO_FATAL_FAILURE(put(1, first, 0xee));
  ASSERT_NO_FATAL_FAILURE(put(1, lastExtension, 0xee));
  auto writing = target(0)->storageTarget->uncommitted();
  ASSERT_OK(writing);
  ASSERT_EQ(*writing, (std::vector<ChunkId>{overlay}));

  // Sparse destination pages span strict prefixes, different suffixes, all three high markers, and the
  // transition to legacy order. Destination-only IDs require deletion before, between, and after source IDs.
  std::vector<ChunkId> removed{id({0x80}), id({0x80, 'a', 0xff}), id({0x81, 0}), id({0xff, 0xff}), id({'m'})};
  for (const auto &chunkId : removed) {
    ASSERT_NO_FATAL_FAILURE(put(1, chunkId, 0xdd));
  }
  removed.push_back(id({0x80, 'd'}));
  ASSERT_NO_FATAL_FAILURE(put(1, removed.back(), 0xcc, ChainVer{1}, ChunkVer{1}, false));

  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  ASSERT_NO_FATAL_FAILURE(expectDestinationChunks(expected, removed));
  auto destinationOverlay = target(1)->storageTarget->queryChunk(overlay);
  ASSERT_OK(destinationOverlay);
  EXPECT_EQ(destinationOverlay->chainVer, ChainVer{3});
  EXPECT_EQ(destinationOverlay->commitVer, ChunkVer{2});
}

TEST_F(TestPagedResync, StaleChainVersionDoesNotCompleteDestination) {
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x11));
  ASSERT_NO_FATAL_FAILURE(beginSync(ChainVer{4}));
  auto result = runSync(ChainVer{3});
  ASSERT_FALSE(result);
  ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.back(), flat::LocalTargetState::ONLINE));
  ASSERT_ERROR(target(1)->storageTarget->queryChunk(ChunkId{1, 1}), StorageCode::kChunkMetadataNotFound);
}

TEST_F(TestPagedResync, DisabledPagingPreservesLegacyResync) {
  ASSERT_TRUE(config_.set_enable_paged_sync(false));
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x11, ChainVer{2}));
  ASSERT_NO_FATAL_FAILURE(put(0, 3, 0x33, ChainVer{2}));
  ASSERT_NO_FATAL_FAILURE(put(1, 3, 0xee));
  ASSERT_NO_FATAL_FAILURE(put(1, 2, 0xee));
  ASSERT_NO_FATAL_FAILURE(put(1, 0, 0xee, ChainVer{1}, ChunkVer{1}, false));

  ASSERT_NO_FATAL_FAILURE(beginSync());
  ASSERT_OK(runSync());
  ASSERT_NO_FATAL_FAILURE(expectDestination({{1, 0x11}, {3, 0x33}}, {0, 2}));
}

TEST_F(TestPagedResync, ScanTimeoutDoesNotCompleteAndCanBeRetried) {
  ASSERT_NO_FATAL_FAILURE(put(0, 1, 0x11));
  ASSERT_NO_FATAL_FAILURE(put(0, 2, 0x22));
  ASSERT_NO_FATAL_FAILURE(beginSync());

  // Establish the resync worker's own connection before using a short RPC timeout. A cold RDMA handshake can
  // exceed that budget and return kConnectTimeout without ever reaching the destination's admission semaphore.
  auto &messenger = StorageServerHelper::components(*storageServers_.front()).syncMessenger;
  auto addresses = target(0)->getSuccessorAddrs();
  ASSERT_OK(addresses);
  auto destination = target(1);
  SyncScanReq req;
  req.vChainId = destination->vChainId;
  req.targetId = destination->targetId;
  req.maxCommitted = config_.metadata_page_size();
  net::UserRequestOptions options;
  options.timeout = 10_s;
  serde::Timestamp timestamp;
  auto page =
      folly::coro::blockingWait(messenger.syncScan(*addresses, req, &options, &timestamp).scheduleOn(&requestExe_));
  ASSERT_OK(page);
  ASSERT_TRUE(page->entries.empty());
  ASSERT_TRUE(page->reachedUpperBound);

  auto &destinationConfig =
      const_cast<StorageOperator::Config &>(StorageServerHelper::components(*storageServers_.back()).config.storage());
  const auto restoreConfig =
      fmt::format("sync_start_max_concurrency = {}", destinationConfig.sync_start_max_concurrency());
  // Keep the real RPC waiting at admission until its client timeout. Use the hot-update API so the semaphore's
  // callback runs, and always release admission before destroying the servers, including on assertion failure.
  auto releaseAdmission = folly::makeGuard([&] {
    auto result = destinationConfig.atomicallyUpdate(std::string_view(restoreConfig));
    EXPECT_TRUE(result) << result.error().describe();
  });
  ASSERT_OK(destinationConfig.atomicallyUpdate(std::string_view("sync_start_max_concurrency = 0")));
  ASSERT_TRUE(config_.set_sync_start_timeout(100_ms));
  ASSERT_ERROR(runSync(), RPCCode::kTimeout);
  ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(*storageServers_.back(), flat::LocalTargetState::ONLINE));
  ASSERT_ERROR(target(1)->storageTarget->queryChunk(ChunkId{1, 1}), StorageCode::kChunkMetadataNotFound);
  ASSERT_ERROR(target(1)->storageTarget->queryChunk(ChunkId{1, 2}), StorageCode::kChunkMetadataNotFound);

  ASSERT_OK(destinationConfig.atomicallyUpdate(std::string_view(restoreConfig)));
  releaseAdmission.dismiss();
  ASSERT_TRUE(config_.set_sync_start_timeout(10_s));
  ASSERT_OK(runSync());
  ASSERT_NO_FATAL_FAILURE(expectDestination({{1, 0x11}, {2, 0x22}}));
}

class TestPagedResyncTwoChains : public TestPagedResync {
 protected:
  TestPagedResyncTwoChains()
      : TestPagedResync(2) {}

  void checkRechecksReleaseOfflineTarget(bool paged);

  void offlineOtherTarget(std::weak_ptr<StorageTarget> &storage) {
    auto &targetMap = TargetMapHelper::targetMap(*storageServers_.front());
    auto other = targetMap.getByChainId(VersionedChainId{chainIds_.at(1)}, true);
    ASSERT_OK(other);
    storage = (*other)->storageTarget;
    ASSERT_OK(targetMap.offlineTarget((*other)->targetId));
  }

  bool waitUntilReleased(const std::weak_ptr<StorageTarget> &storage) {
    const auto deadline = RelativeTime::now() + 10_s;
    while (!storage.expired() && RelativeTime::now() < deadline) {
      std::this_thread::sleep_for(10_ms);
    }
    return storage.expired();
  }
};

TEST_F(TestPagedResyncTwoChains, RepairDoesNotPinOtherOfflineTargets) {
  // Keep every repair of the chain in one metadata subpage, as a full resync to an empty destination does.
  ASSERT_TRUE(config_.set_metadata_page_size(16));
  for (uint64_t id = 1; id <= 4; ++id) {
    ASSERT_NO_FATAL_FAILURE(put(0, id, id));
  }
  ASSERT_NO_FATAL_FAILURE(beginSync());

  // Repairs follow descending ID order: (4, 3), (2, 1). Block one source chunk in each batch.
  const std::array<uint64_t, 2> blockedIds{4, 2};
  std::array<folly::coro::Baton, 2> batons;
  std::array<std::optional<CoLockManager<>::Guard>, 2> locks;
  auto source = target(0)->storageTarget;
  for (size_t i = 0; i < blockedIds.size(); ++i) {
    locks[i].emplace(source->lockChunk(batons[i], ChunkId{1, blockedIds[i]}, "paged-resync-pin-test"));
    ASSERT_TRUE(locks[i]->locked());
  }

  auto syncing = std::async(std::launch::async, [&] { return runSync(); });
  auto releaseLocks = folly::makeGuard([&] {
    for (auto &lock : locks) {
      lock.reset();
    }
  });

  ASSERT_TRUE(waitForRemaining(4));
  std::weak_ptr<StorageTarget> otherStorage;
  ASSERT_NO_FATAL_FAILURE(offlineOtherTarget(otherStorage));
  // The blocked batch may still hold a snapshot taken before the offline transition; the next batch must not.
  locks[0].reset();
  ASSERT_TRUE(waitForRemaining(2));

  // Once released, the offline target can be reloaded while the resync is still forwarding.
  ASSERT_TRUE(waitUntilReleased(otherStorage));

  locks[1].reset();
  ASSERT_OK(syncing.get());
  ASSERT_TRUE(waitForRemaining(0));
}

void TestPagedResyncTwoChains::checkRechecksReleaseOfflineTarget(bool paged) {
  ASSERT_TRUE(config_.set_enable_paged_sync(paged));
  ASSERT_TRUE(config_.set_metadata_page_size(16));
  for (uint64_t id : {1, 2}) {
    ASSERT_NO_FATAL_FAILURE(put(0, id, 0x11, ChainVer{3}));
    ASSERT_NO_FATAL_FAILURE(put(1, id, 0x22, ChainVer{3}));
  }
  ASSERT_NO_FATAL_FAILURE(beginSync());

  // Both the full syncStart dump and syncScan return these legacy-encoded IDs in descending order.
  const ChunkId first{1, 2}, second{1, 1};
  auto source = target(0)->storageTarget;
  const std::map<ChunkId, bool> readers{{first, true}, {second, true}};
  auto locks = folly::coro::blockingWait(source->lockChunks(readers, "hold checksum rechecks"));

  // A shared try-lock succeeds until an exclusive recheck is queued ahead of it.
  auto waitForRecheck = [&](const ChunkId &id) {
    const auto deadline = RelativeTime::now() + 10_s;
    do {
      folly::coro::Baton baton;
      auto probe = source->tryLockChunkShared(baton, id, "probe queued checksum recheck");
      if (!probe.locked()) {
        return true;
      }
      std::this_thread::sleep_for(10_ms);
    } while (RelativeTime::now() < deadline);
    return false;
  };
  auto syncing = std::async(std::launch::async, [&] { return runSync(); });
  auto releaseLocks = folly::makeGuard([&] { locks.second.clear(); });

  ASSERT_TRUE(waitForRecheck(first));
  // The worker has collected both mismatches. Make the live replicas agree before each locked reread.
  ASSERT_NO_FATAL_FAILURE(put(1, first, 0x11, ChainVer{3}));
  ASSERT_NO_FATAL_FAILURE(put(1, second, 0x11, ChainVer{3}));
  std::weak_ptr<StorageTarget> otherStorage;
  ASSERT_NO_FATAL_FAILURE(offlineOtherTarget(otherStorage));
  locks.second.pop_back();  // lockChunks returned guards in ascending ID order.

  ASSERT_TRUE(waitForRecheck(second));
  ASSERT_TRUE(waitUntilReleased(otherStorage));
  locks.second.clear();
  ASSERT_OK(syncing.get());
}

TEST_F(TestPagedResyncTwoChains, SamePageChecksumRechecksReleaseOfflineTarget) {
  checkRechecksReleaseOfflineTarget(/*paged=*/true);
}

TEST_F(TestPagedResyncTwoChains, LegacyChecksumRechecksReleaseOfflineTarget) {
  checkRechecksReleaseOfflineTarget(/*paged=*/false);
}

}  // namespace
}  // namespace hf3fs::storage::test
