#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <unistd.h>

#include "chunk_engine/src/cxx.rs.h"
#include "client/storage/StorageMessenger.h"
#include "common/monitor/Monitor.h"
#include "storage/store/ChunkEngine.h"
#include "storage/update/UpdateJob.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

int64_t countImportantEvent(const std::vector<monitor::Sample> &samples, std::string_view eventType) {
  int64_t count = 0;
  for (const auto &sample : samples) {
    if (sample.name != "storage.important_event" || !sample.isNumber()) {
      continue;
    }
    const auto tags = sample.tags.asMap();
    auto instance = tags.find("instance");
    if (instance != tags.end() && instance->second == eventType) {
      count += sample.number();
    }
  }
  return count;
}

class TestBatchReadOffline : public UnitTestFabric, public ::testing::Test {
 protected:
  TestBatchReadOffline()
      : UnitTestFabric(SystemSetupConfig{
            128_KB /*chunkSize*/,
            2 /*numChains*/,
            1 /*numReplicas*/,
            1 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    // Drain background verification before injecting corruption so the tested RPC
    // detects the error and offlines the disk.
    serverConfigs_.front().verify_worker().set_enable_verify(false);
    ASSERT_OK(StorageServerHelper::components(*storageServers_.front()).verifyWorker.stopAndJoin());
  }

  void TearDown() override { tearDownStorageSystem(); }
};

TEST_F(TestBatchReadOffline, ChecksumMismatchOfflinesAllTargetsOnDisk) {
  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  auto &server = *storageServers_.front();
  // Exercise FORCE_VERIFY_CHECKSUM independently of the fabric's default verification setting.
  auto &storageConfig = const_cast<StorageOperator::Config &>(StorageServerHelper::components(server).config.storage());
  storageConfig.set_verify_all_fragments(false);
  auto &targetMap = TargetMapHelper::targetMap(server);
  ASSERT_EQ(targetMap.snapshot()->getTargets().size(), 2);

  const auto chainId = firstChainId_;
  const auto chunkId = ChunkId{1, 1};
  std::vector<uint8_t> data(setupConfig_.chunk_size(), 0xA5);
  ASSERT_TRUE(writeToChunks(chainId, chunkId, ChunkId{1, 2}, data));

  auto targetResult = targetMap.getByChainId(VersionedChainId{chainId}, true);
  ASSERT_OK(targetResult);
  auto target = *targetResult;
  auto &storageTargets = StorageTargetsHelper::storageTargets(server);
  auto &engine = const_cast<chunk_engine::Engine &>(*storageTargets.engines().at(target->storageTarget->diskIndex()));

  std::string key;
  key.reserve(sizeof(target->prefixId) + chunkId.data().size());
  key.append(reinterpret_cast<const char *>(&target->prefixId), sizeof(target->prefixId));
  key.append(chunkId.data());
  std::string error;
  const auto *rawChunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(rawChunk, nullptr);
  auto releaseChunk = folly::makeGuard([&] { engine.release_raw_chunk(rawChunk); });
  ASSERT_TRUE(rawChunk->raw_inline_data().empty());
  ASSERT_EQ(rawChunk->raw_fragment_checksums().size(), 2);

  // Corrupt the stored data while keeping both whole-chunk and fragment checksums intact.
  const auto fdAndOffset = rawChunk->fd_and_offset();
  const uint8_t corruptedByte = data.front() ^ 0xFF;
  ASSERT_EQ(::pwrite(fdAndOffset.normal_fd, &corruptedByte, 1, fdAndOffset.offset), 1);

  BatchReadReq req;
  req.payloads.emplace_back();
  req.payloads.back().key = GlobalKey{target->vChainId, chunkId};
  req.payloads.back().length = data.size();
  req.checksumType = ChecksumType::CRC32C;
  BITFLAGS_SET(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT);
  BITFLAGS_SET(req.featureFlags, FeatureFlags::FORCE_VERIFY_CHECKSUM);

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestBatchReadOffline"));
  auto serverAddress = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(messenger.batchRead(serverAddress, req));
  ASSERT_OK(rsp);
  ASSERT_EQ(rsp->results.size(), 1);
  ASSERT_ERROR(rsp->results.front().lengthInfo, StorageCode::kChecksumMismatch);
  ASSERT_TRUE(TargetMapHelper::checkLocalTargetState(server, flat::LocalTargetState::OFFLINE));

  collector.collectAll(0, samples, false);
  EXPECT_GE(countImportantEvent(samples, "ReadChecksumMismatch"), 1);
  EXPECT_EQ(countImportantEvent(samples, "TargetOffline"), 2);
}

TEST_F(TestBatchReadOffline, FragmentsAreVerifiedWhenClientRequestsNoChecksum) {
  auto &server = *storageServers_.front();
  auto &storageConfig = const_cast<StorageOperator::Config &>(StorageServerHelper::components(server).config.storage());
  storageConfig.set_verify_all_fragments(false);
  auto &targetMap = TargetMapHelper::targetMap(server);

  const auto chunkId = ChunkId{5, 1};
  std::vector<uint8_t> data(setupConfig_.chunk_size(), 0xA5);
  ASSERT_TRUE(writeToChunks(firstChainId_, chunkId, ChunkId{5, 2}, data));

  auto targetResult = targetMap.getByChainId(VersionedChainId{firstChainId_}, true);
  ASSERT_OK(targetResult);
  auto target = *targetResult;
  auto &storageTargets = StorageTargetsHelper::storageTargets(server);
  auto &engine = const_cast<chunk_engine::Engine &>(*storageTargets.engines().at(target->storageTarget->diskIndex()));

  BatchReadReq req;
  // One read inside a fragment, and one that covers both fragments.
  for (auto [offset, length] : {std::pair{4096U, 4096U}, std::pair{0U, uint32_t(data.size())}}) {
    req.payloads.emplace_back();
    req.payloads.back().key = GlobalKey{target->vChainId, chunkId};
    req.payloads.back().offset = offset;
    req.payloads.back().length = length;
  }
  req.checksumType = ChecksumType::NONE;
  BITFLAGS_SET(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT);

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestReadWithoutChecksum"));
  auto serverAddress = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(messenger.batchRead(serverAddress, req));
  ASSERT_OK(rsp);
  ASSERT_EQ(rsp->results.size(), 2);
  for (size_t i = 0; i < rsp->results.size(); ++i) {
    ASSERT_RESULT_EQ(req.payloads[i].length, rsp->results[i].lengthInfo);
    EXPECT_EQ(rsp->results[i].checksum, ChecksumInfo{});
  }

  std::string key;
  key.reserve(sizeof(target->prefixId) + chunkId.data().size());
  key.append(reinterpret_cast<const char *>(&target->prefixId), sizeof(target->prefixId));
  key.append(chunkId.data());
  std::string error;
  const auto *rawChunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(rawChunk, nullptr);
  auto releaseChunk = folly::makeGuard([&] { engine.release_raw_chunk(rawChunk); });
  const auto fdAndOffset = rawChunk->fd_and_offset();
  const uint8_t corruptedByte = data.front() ^ 0xFF;
  ASSERT_EQ(::pwrite(fdAndOffset.normal_fd, &corruptedByte, 1, fdAndOffset.offset + 4096), 1);

  rsp = folly::coro::blockingWait(messenger.batchRead(serverAddress, req));
  ASSERT_OK(rsp);
  ASSERT_EQ(rsp->results.size(), 2);
  ASSERT_ERROR(rsp->results[0].lengthInfo, StorageCode::kChecksumMismatch);
  ASSERT_ERROR(rsp->results[1].lengthInfo, StorageCode::kChecksumMismatch);
  EXPECT_TRUE(TargetMapHelper::checkLocalTargetState(server, flat::LocalTargetState::OFFLINE));
}

TEST_F(TestBatchReadOffline, IncomingWriteChecksumMismatchIsNotTreatedAsDiskCorruption) {
  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  auto &server = *storageServers_.front();
  auto &targetMap = TargetMapHelper::targetMap(server);
  auto targetResult = targetMap.getByChainId(VersionedChainId{firstChainId_}, true);
  ASSERT_OK(targetResult);
  auto target = *targetResult;
  auto &storageTargets = StorageTargetsHelper::storageTargets(server);
  auto &engine = const_cast<chunk_engine::Engine &>(*storageTargets.engines().at(target->storageTarget->diskIndex()));

  const auto chunkId = ChunkId{2, 1};
  std::vector<uint8_t> data(1024, 0x5A);
  auto actualChecksum = ChecksumInfo::create(ChecksumType::CRC32C, data.data(), data.size());
  auto badChecksum = actualChecksum;
  badChecksum.value ^= 1;

  UpdateIO updateIO;
  updateIO.updateType = UpdateType::WRITE;
  updateIO.length = data.size();
  updateIO.chunkSize = setupConfig_.chunk_size();
  updateIO.updateVer = ChunkVer{1};
  updateIO.key.chunkId = chunkId;
  updateIO.key.vChainId = target->vChainId;
  updateIO.checksum = badChecksum;
  updateIO.inlinebuf.data = data;

  // Verify the Rust/CXX sideband before exercising the request-level event path.
  CommitContext commitCtx;
  ServiceRequestContext requestCtx{"unittest"};
  UpdateJob updateJob(requestCtx, updateIO, commitCtx, {}, target->storageTarget);
  updateJob.state().data = data.data();
  const auto &config = serverConfigs_.front().targets().storage_target();
  auto directResult = ChunkEngine::update(engine, updateJob, target->prefixId, config);
  ASSERT_ERROR(directResult, StorageCode::kChecksumMismatch);
  EXPECT_EQ(updateJob.state().checksumMismatchSource, UpdateChecksumMismatchSource::IncomingWrite);
  EXPECT_EQ(updateJob.state().checksumMismatchExpected, badChecksum);
  EXPECT_EQ(updateJob.state().checksumMismatchActual, actualChecksum);

  UpdateReq req;
  req.payload = updateIO;
  req.options.skipDeduplication = true;
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestIncomingChecksumMismatch"));
  auto serverAddress = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(messenger.update(serverAddress, req));
  ASSERT_ERROR(rsp, StorageCode::kChecksumMismatch);
  EXPECT_TRUE(TargetMapHelper::checkLocalTargetState(server, flat::LocalTargetState::UPTODATE));

  collector.collectAll(0, samples, false);
  EXPECT_EQ(countImportantEvent(samples, "ReadChecksumMismatch"), 0);
  EXPECT_GE(countImportantEvent(samples, "WriteChecksumMismatch"), 1);
  EXPECT_EQ(countImportantEvent(samples, "TargetOffline"), 0);
}

TEST_F(TestBatchReadOffline, StoredDataChecksumMismatchDuringUpdateOfflinesAllTargetsOnDisk) {
  auto &server = *storageServers_.front();
  auto &targetMap = TargetMapHelper::targetMap(server);
  ASSERT_EQ(targetMap.snapshot()->getTargets().size(), 2);

  const auto chainId = firstChainId_;
  const auto chunkId = ChunkId{3, 1};
  std::vector<uint8_t> data(setupConfig_.chunk_size(), 0xA5);
  ASSERT_TRUE(writeToChunks(chainId, chunkId, ChunkId{3, 2}, data));

  auto targetResult = targetMap.getByChainId(VersionedChainId{chainId}, true);
  ASSERT_OK(targetResult);
  auto target = *targetResult;
  auto &storageTargets = StorageTargetsHelper::storageTargets(server);
  auto &engine = const_cast<chunk_engine::Engine &>(*storageTargets.engines().at(target->storageTarget->diskIndex()));
  auto chunkResult = ChunkEngine::queryChunk(engine, chunkId, target->prefixId);
  ASSERT_OK(chunkResult);

  std::string key;
  key.reserve(sizeof(target->prefixId) + chunkId.data().size());
  key.append(reinterpret_cast<const char *>(&target->prefixId), sizeof(target->prefixId));
  key.append(chunkId.data());
  std::string error;
  const auto *rawChunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(rawChunk, nullptr);
  auto releaseChunk = folly::makeGuard([&] { engine.release_raw_chunk(rawChunk); });
  const auto fdAndOffset = rawChunk->fd_and_offset();
  auto corruptedData = data;
  corruptedData.front() ^= 0xFF;
  ASSERT_EQ(::pwrite(fdAndOffset.normal_fd, corruptedData.data(), 1, fdAndOffset.offset), 1);

  std::vector<uint8_t> patch{0x6B};
  UpdateIO updateIO;
  updateIO.updateType = UpdateType::WRITE;
  updateIO.offset = 1;
  updateIO.length = patch.size();
  updateIO.chunkSize = setupConfig_.chunk_size();
  updateIO.updateVer = ChunkVer{chunkResult->commitVer.toUnderType() + 1};
  updateIO.key.chunkId = chunkId;
  updateIO.key.vChainId = target->vChainId;
  updateIO.checksum = ChecksumInfo::create(ChecksumType::CRC32C, patch.data(), patch.size());
  updateIO.inlinebuf.data = patch;

  // Verify source and structured checksum values across the Rust/CXX bridge.
  CommitContext commitCtx;
  ServiceRequestContext requestCtx{"unittest"};
  UpdateJob updateJob(requestCtx, updateIO, commitCtx, {}, target->storageTarget);
  updateJob.state().data = patch.data();
  const auto &config = serverConfigs_.front().targets().storage_target();
  auto directResult = ChunkEngine::update(engine, updateJob, target->prefixId, config);
  ASSERT_ERROR(directResult, StorageCode::kChecksumMismatch);
  EXPECT_EQ(updateJob.state().checksumMismatchSource, UpdateChecksumMismatchSource::StoredDataRead);
  EXPECT_EQ(updateJob.state().checksumMismatchExpected,
            ChecksumInfo::create(ChecksumType::CRC32C, data.data(), kFragmentSize));
  EXPECT_EQ(updateJob.state().checksumMismatchActual,
            ChecksumInfo::create(ChecksumType::CRC32C, corruptedData.data(), kFragmentSize));

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  UpdateReq req;
  req.payload = updateIO;
  req.options.skipDeduplication = true;
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestStoredChecksumMismatch"));
  auto serverAddress = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(messenger.update(serverAddress, req));
  ASSERT_ERROR(rsp, StorageCode::kChecksumMismatch);
  EXPECT_TRUE(TargetMapHelper::checkLocalTargetState(server, flat::LocalTargetState::OFFLINE));

  collector.collectAll(0, samples, false);
  EXPECT_GE(countImportantEvent(samples, "ReadChecksumMismatch"), 1);
  EXPECT_EQ(countImportantEvent(samples, "WriteChecksumMismatch"), 0);
  EXPECT_EQ(countImportantEvent(samples, "TargetOffline"), 2);
}

TEST_F(TestBatchReadOffline, StoredDataReadIoFailureDuringUpdateIsClassifiedAsRead) {
  auto &server = *storageServers_.front();
  auto &targetMap = TargetMapHelper::targetMap(server);
  ASSERT_EQ(targetMap.snapshot()->getTargets().size(), 2);

  const auto chainId = firstChainId_;
  const auto chunkId = ChunkId{4, 1};
  std::vector<uint8_t> data(setupConfig_.chunk_size(), 0xA5);
  ASSERT_TRUE(writeToChunks(chainId, chunkId, ChunkId{4, 2}, data));

  auto targetResult = targetMap.getByChainId(VersionedChainId{chainId}, true);
  ASSERT_OK(targetResult);
  auto target = *targetResult;
  auto &storageTargets = StorageTargetsHelper::storageTargets(server);
  auto &engine = const_cast<chunk_engine::Engine &>(*storageTargets.engines().at(target->storageTarget->diskIndex()));
  auto chunkResult = ChunkEngine::queryChunk(engine, chunkId, target->prefixId);
  ASSERT_OK(chunkResult);

  std::string key;
  key.reserve(sizeof(target->prefixId) + chunkId.data().size());
  key.append(reinterpret_cast<const char *>(&target->prefixId), sizeof(target->prefixId));
  key.append(chunkId.data());
  std::string error;
  const auto *rawChunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(rawChunk, nullptr);
  auto releaseChunk = folly::makeGuard([&] { engine.release_raw_chunk(rawChunk); });
  const auto fdAndOffset = rawChunk->fd_and_offset();
  ASSERT_EQ(::ftruncate(fdAndOffset.normal_fd, fdAndOffset.offset), 0);

  std::vector<uint8_t> patch{0x6B};
  UpdateIO updateIO;
  updateIO.updateType = UpdateType::WRITE;
  updateIO.offset = 1;
  updateIO.length = patch.size();
  updateIO.chunkSize = setupConfig_.chunk_size();
  updateIO.updateVer = ChunkVer{chunkResult->commitVer.toUnderType() + 1};
  updateIO.key.chunkId = chunkId;
  updateIO.key.vChainId = target->vChainId;
  updateIO.checksum = ChecksumInfo::create(ChecksumType::CRC32C, patch.data(), patch.size());
  updateIO.inlinebuf.data = patch;

  CommitContext commitCtx;
  ServiceRequestContext requestCtx{"unittest"};
  UpdateJob updateJob(requestCtx, updateIO, commitCtx, {}, target->storageTarget);
  updateJob.state().data = patch.data();
  const auto &config = serverConfigs_.front().targets().storage_target();
  auto directResult = ChunkEngine::update(engine, updateJob, target->prefixId, config);
  ASSERT_ERROR(directResult, StorageCode::kChunkReadFailed);
  EXPECT_EQ(updateJob.state().ioErrorSource, UpdateIoErrorSource::StoredDataRead);

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  UpdateReq req;
  req.payload = updateIO;
  req.options.skipDeduplication = true;
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestStoredReadIoFailure"));
  auto serverAddress = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(messenger.update(serverAddress, req));
  ASSERT_ERROR(rsp, StorageCode::kChunkReadFailed);
  EXPECT_TRUE(TargetMapHelper::checkLocalTargetState(server, flat::LocalTargetState::OFFLINE));
  auto usage = folly::coro::blockingWait(
      StorageServerHelper::components(server).storageOperator.chunkEngineUsage(ChunkEngineUsageReq{}));
  ASSERT_OK(usage);
  ASSERT_EQ(usage->disks.size(), 1);
  EXPECT_TRUE(usage->disks.front().diskError);

  collector.collectAll(0, samples, false);
  EXPECT_GE(countImportantEvent(samples, "DiskReadFailure"), 1);
  EXPECT_EQ(countImportantEvent(samples, "DiskWriteFailure"), 0);
  EXPECT_EQ(countImportantEvent(samples, "TargetOffline"), 2);
}

}  // namespace
}  // namespace hf3fs::storage::test
