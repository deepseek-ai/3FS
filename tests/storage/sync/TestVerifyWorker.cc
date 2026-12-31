#include <folly/ScopeGuard.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <mutex>
#include <thread>

#include "chunk_engine/src/cxx.rs.h"
#include "client/storage/TargetSelection.h"
#include "common/serde/Serde.h"
#include "storage/service/StorageServer.h"
#include "storage/store/ChunkEngine.h"
#include "storage/update/UpdateJob.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

class ManualVerifyWorker : public VerifyWorker {
 public:
  using VerifyWorker::handleJob;
  using VerifyWorker::VerifyWorker;
};

class CriticalLogs : public folly::LogHandler {
 public:
  void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
    if (message.getLevel() >= folly::LogLevel::CRITICAL) {
      auto lock = std::unique_lock(mutex_);
      messages_.push_back(message.getMessage());
    }
  }
  void flush() override {}
  folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig{"critical_logs"}; }

  // Return the messages that contain the text.
  std::vector<std::string> find(std::string_view text) {
    auto lock = std::unique_lock(mutex_);
    std::vector<std::string> found;
    for (auto &message : messages_) {
      if (message.find(text) != std::string::npos) found.push_back(message);
    }
    return found;
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> messages_;
};

class TestVerifyWorker : public UnitTestFabric, public ::testing::Test {
 protected:
  TestVerifyWorker()
      : UnitTestFabric(SystemSetupConfig{
            128_KB /*chunkSize*/,
            1 /*numChains*/,
            3 /*numReplicas*/,
            3 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }
};

TEST_F(TestVerifyWorker, OfflineCorruptedTarget) {
  // 1. register a block of memory.
  std::vector<uint8_t> memoryBlock(setupConfig_.chunk_size(), 0xFF);
  auto regRes = storageClient_->registerIOBuffer(&memoryBlock[0], memoryBlock.size());
  ASSERT_OK(regRes);
  std::fill(memoryBlock.begin(), memoryBlock.end(), 0x01);

  // 2. create write io.
  auto ioBuffer = std::move(*regRes);
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               setupConfig_.chunk_size() /*length*/,
                                               setupConfig_.chunk_size() /*chunkSize*/,
                                               &memoryBlock[0],
                                               &ioBuffer);

  // 3. first write.
  client::WriteOptions options;
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo(), options));
  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_EQ(writeIO.length, writeIO.result.lengthInfo.value());

  // 4. modify raw chunk.
  const_cast<VerifyWorker::Config &>(StorageServerHelper::components(*storageServers_[0]).config.verify_worker())
      .set_enable_fatal_log(false);
  auto &middleServer = *storageServers_[1];
  auto target = TargetMapHelper::targetMap(middleServer).getByChainId(VersionedChainId{chainId}, true).value();
  auto &storageTargets = StorageTargetsHelper::storageTargets(middleServer);
  auto &engine = const_cast<chunk_engine::Engine &>(*storageTargets.engines().front());
  auto queryResult = ChunkEngine::queryChunk(engine, chunkId, target->prefixId);
  ASSERT_OK(queryResult);

  UpdateIO updateIO;
  updateIO.updateType = UpdateType::WRITE;
  updateIO.length = setupConfig_.chunk_size();
  updateIO.updateVer = queryResult->commitVer;
  updateIO.key.chunkId = chunkId;
  updateIO.key.vChainId = target->vChainId;
  UpdateOptions updateOptions;
  updateOptions.isSyncing = true;
  updateOptions.commitChainVer = ChainVer{target->vChainId.chainVer};
  CommitContext commitCtx;
  ServiceRequestContext requestCtx{"unittest"};
  UpdateJob updateJob(requestCtx, updateIO, commitCtx, updateOptions, target->storageTarget);
  updateJob.state().data = memoryBlock.data();
  const auto &config = serverConfigs_.at(1).targets().storage_target();
  ASSERT_OK(ChunkEngine::update(engine, updateJob, target->prefixId, config));
  auto &rawMeta = const_cast<chunk_engine::RawMeta &>(commitCtx.chunk.writing_chunk()->raw_meta());
  --rawMeta.len;

  UpdateJob commitJob(requestCtx, commitCtx, updateOptions, target->storageTarget);
  auto commitJobPtr = &commitJob;
  ChunkEngine::batchPersistAndCommit(engine, std::span(&commitJobPtr, 1), true);
  ASSERT_OK(commitJob.result().lengthInfo);

  for (auto waitTimes = 0_s; waitTimes < 40_s; waitTimes += 1_s) {
    std::this_thread::sleep_for(1_s);  // wait offline done.
    if (TargetMapHelper::checkLocalTargetState(middleServer, flat::LocalTargetState::OFFLINE)) {
      break;
    }
  }
  ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(middleServer, flat::LocalTargetState::OFFLINE));
}

TEST_F(TestVerifyWorker, OfflineDetectedCorruptionWithStoragePeerAuthentication) {
  for (size_t i = 0; i < serverConfigs_.size(); ++i) {
    auto &components = StorageServerHelper::components(*storageServers_[i]);
    ASSERT_OK(components.verifyWorker.stopAndJoin());
    ASSERT_OK(serverConfigs_[i].storage().atomicallyUpdate(std::string_view{"[admin_auth]\nenabled = true\n"}));
    // The fake cannot authorize any user token, so success must use the registered storage peer.
    ASSERT_ERROR(folly::coro::blockingWait(components.mgmtdClient.load()->validateStorageAdmin(flat::UserInfo{}, 1_s)),
                 StatusCode::kNotImplemented);
  }

  const ChunkId chunkId(1, 1);
  std::vector<uint8_t> data(4096, 0x5a);
  auto writeResult = writeToChunk(firstChainId_, chunkId, data);
  ASSERT_OK(writeResult.lengthInfo);
  auto &middleServer = *storageServers_[1];
  auto targetResult = TargetMapHelper::targetMap(middleServer).getByChainId(VersionedChainId{firstChainId_}, true);
  ASSERT_OK(targetResult);
  const auto targetId = (*targetResult)->targetId;
  ASSERT_FALSE((*targetResult)->diskError);
  ASSERT_FALSE((*targetResult)->offlineUponUserRequest);

  // Seed the completed checksum-check result to isolate VerifyWorker's remote management step.
  // Actual read corruption offlines the disk locally before that RPC, as covered by the preceding test.
  VerifyWorker::Job job;
  job.type = VerifyWorker::JobType::Verify;
  job.vChainId = (*targetResult)->vChainId;
  job.checksumMismatched.emplace_back(chunkId, 1);
  auto config = serverConfigs_.front().verify_worker();
  config.set_enable_fatal_log(false);
  ManualVerifyWorker worker(config, StorageServerHelper::components(*storageServers_.front()));
  ASSERT_ERROR(folly::coro::blockingWait(worker.handleJob(job).scheduleOn(&requestExe_)),
               StorageCode::kChecksumMismatch);
  ASSERT_OK(worker.stopAndJoin());

  auto offlineTarget = TargetMapHelper::targetMap(middleServer).getByTargetId(targetId);
  ASSERT_OK(offlineTarget);
  EXPECT_EQ((*offlineTarget)->localState, flat::LocalTargetState::OFFLINE);
  EXPECT_TRUE((*offlineTarget)->offlineUponUserRequest);
  EXPECT_FALSE((*offlineTarget)->diskError);
}

TEST_F(TestVerifyWorker, ReportAllReplicasCorruptedPerChunk) {
  for (auto &server : storageServers_) {
    ASSERT_OK(StorageServerHelper::components(*server).verifyWorker.stopAndJoin());
  }
  auto targetResult =
      TargetMapHelper::targetMap(*storageServers_.front()).getByChainId(VersionedChainId{firstChainId_}, true);
  ASSERT_OK(targetResult);

  auto logs = std::make_shared<CriticalLogs>();
  auto *category = folly::LoggerDB::get().getCategory("src.storage.sync.VerifyWorker.cc");
  category->addHandler(logs);
  auto removeHandler = folly::makeGuard([&] { category->clearHandlers(); });

  auto config = serverConfigs_.front().verify_worker();
  config.set_enable_fatal_log(false);
  config.set_offline_corrupted_target(true);
  ManualVerifyWorker worker(config, StorageServerHelper::components(*storageServers_.front()));
  auto verify = [&](std::vector<std::pair<ChunkId, size_t>> checksumMismatched) {
    VerifyWorker::Job job;
    job.type = VerifyWorker::JobType::Verify;
    job.vChainId = (*targetResult)->vChainId;
    job.checksumMismatched = std::move(checksumMismatched);
    return folly::coro::blockingWait(worker.handleJob(job).scheduleOn(&requestExe_));
  };

  // Every replica has a corrupted chunk, but every chunk has two good replicas.
  const ChunkId first(1, 1), second(1, 2), third(1, 3);
  ASSERT_OK(verify({{first, 0}, {second, 1}, {third, 2}}));
  EXPECT_EQ(logs->find("not offlining any target").size(), 1);
  EXPECT_TRUE(logs->find("all available replicas are corrupted!").empty());

  // DFATAL aborts in debug builds.
  if constexpr (!folly::kIsDebug) {
    ASSERT_OK(verify({{first, 0}, {second, 0}, {second, 1}, {second, 2}}));
    auto messages = logs->find("all available replicas are corrupted!");
    ASSERT_EQ(messages.size(), 1);
    EXPECT_NE(messages.front().find(fmt::format("chunk id {}", second)), std::string::npos) << messages.front();
  }
  ASSERT_OK(worker.stopAndJoin());

  for (auto &server : storageServers_) {
    EXPECT_TRUE(TargetMapHelper::checkLocalTargetState(*server, flat::LocalTargetState::UPTODATE));
  }
}

}  // namespace
}  // namespace hf3fs::storage::test
