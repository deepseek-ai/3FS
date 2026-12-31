#include <folly/Portability.h>
#include <folly/ScopeGuard.h>
#include <string>
#include <unistd.h>
#include <vector>

#include "chunk_engine/src/cxx.rs.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Duration.h"
#include "storage/store/ChunkEngine.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

using namespace hf3fs::test;

class TestReadChecksumMismatch : public UnitTestFabric, public ::testing::Test {
 protected:
  TestReadChecksumMismatch()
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
    for (size_t i = 0; i < storageServers_.size(); ++i) {
      // Only the reads of the test may find the corrupt data.
      serverConfigs_[i].verify_worker().set_enable_verify(false);
      ASSERT_OK(StorageServerHelper::components(*storageServers_[i]).verifyWorker.stopAndJoin());
    }
    data_.assign(setupConfig_.chunk_size(), 0xA5);
    ASSERT_OK(writeToChunk(firstChainId_, kChunkId, data_).lengthInfo);

    options_.retry().set_init_wait_time(10_s);
    options_.retry().set_max_wait_time(10_s);
    options_.retry().set_max_retry_time(30_s);
  }

  void TearDown() override { tearDownStorageSystem(); }

  std::pair<chunk_engine::Engine *, PrefixId> engineAndPrefix(StorageServer &server) {
    auto target = TargetMapHelper::targetMap(server).getByChainId(VersionedChainId{firstChainId_}, true).value();
    auto &engines = StorageTargetsHelper::storageTargets(server).engines();
    return {const_cast<chunk_engine::Engine *>(&*engines.at(target->storageTarget->diskIndex())), target->prefixId};
  }

  // Change one byte on disk and leave the chunk metadata as it is.
  void corruptChunk(StorageServer &server) {
    auto [enginePtr, prefixId] = engineAndPrefix(server);
    auto &engine = *enginePtr;

    std::string key(reinterpret_cast<const char *>(&prefixId), sizeof(prefixId));
    key.append(kChunkId.data());
    std::string error;
    const auto *rawChunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_NE(rawChunk, nullptr);
    SCOPE_EXIT { engine.release_raw_chunk(rawChunk); };

    const auto fdAndOffset = rawChunk->fd_and_offset();
    const uint8_t corruptedByte = data_.front() ^ 0xFF;
    ASSERT_EQ(::pwrite(fdAndOffset.normal_fd, &corruptedByte, 1, fdAndOffset.offset), 1);
  }

  bool isOffline(size_t server) {
    return TargetMapHelper::checkLocalTargetState(*storageServers_[server], flat::LocalTargetState::OFFLINE);
  }

  Result<uint32_t> readChunk(TargetSelectionMode mode) {
    options_.targetSelection().set_mode(mode);
    readData_.assign(data_.size(), 0);
    return readFromChunk(firstChainId_, kChunkId, readData_, 0, readData_.size(), options_).lengthInfo;
  }

  const ChunkId kChunkId{1, 1};
  std::vector<uint8_t> data_;
  std::vector<uint8_t> readData_;
  ReadOptions options_;
};

TEST_F(TestReadChecksumMismatch, RetryOnOtherTarget) {
  corruptChunk(*storageServers_[0]);
  corruptChunk(*storageServers_[1]);

  const auto start = RelativeTime::now();
  ASSERT_RESULT_EQ(data_.size(), readChunk(TargetSelectionMode::PreferHead));
  EXPECT_EQ(readData_, data_);
  // The mismatches are retried without backoff.
  EXPECT_LT(RelativeTime::now() - start, 5_s);
  // Both corrupt replicas were read.
  EXPECT_TRUE(isOffline(0));
  EXPECT_TRUE(isOffline(1));
}

TEST_F(TestReadChecksumMismatch, RetryWhenOnlyTheClientFindsTheMismatch) {
  if (folly::kIsDebug) GTEST_SKIP() << "ReadIO::verifyChecksum() aborts in debug builds";

  for (auto &server : storageServers_) {
    auto &config = const_cast<StorageOperator::Config &>(StorageServerHelper::components(*server).config.storage());
    config.set_verify_all_fragments(false);
  }
  corruptChunk(*storageServers_[0]);

  ASSERT_ERROR(readChunk(TargetSelectionMode::HeadTarget), StorageClientCode::kChecksumMismatch);
  EXPECT_FALSE(isOffline(0));

  ASSERT_RESULT_EQ(data_.size(), readChunk(TargetSelectionMode::PreferHead));
  EXPECT_EQ(readData_, data_);
}

TEST_F(TestReadChecksumMismatch, FailWhenAllTargetsMismatch) {
  for (auto &server : storageServers_) corruptChunk(*server);

  const auto start = RelativeTime::now();
  ASSERT_ERROR(readChunk(TargetSelectionMode::PreferHead), StorageClientCode::kChecksumMismatch);
  EXPECT_LT(RelativeTime::now() - start, 5_s);
  for (size_t i = 0; i < storageServers_.size(); ++i) EXPECT_TRUE(isOffline(i)) << i;
}

TEST_F(TestReadChecksumMismatch, MissingChunkDoesNotHideMismatch) {
  corruptChunk(*storageServers_[0]);
  for (size_t i = 1; i < storageServers_.size(); ++i) {
    auto [engine, prefixId] = engineAndPrefix(*storageServers_[i]);
    ASSERT_OK(ChunkEngine::removeAllChunks(*engine, prefixId));
  }

  ASSERT_ERROR(readChunk(TargetSelectionMode::TailTarget), StorageClientCode::kChunkNotFound);
  ASSERT_ERROR(readChunk(TargetSelectionMode::PreferHead), StorageClientCode::kChecksumMismatch);
}

TEST_F(TestReadChecksumMismatch, FixedTargetDoesNotFailOver) {
  corruptChunk(*storageServers_[0]);

  ASSERT_ERROR(readChunk(TargetSelectionMode::HeadTarget), StorageClientCode::kChecksumMismatch);
  ASSERT_RESULT_EQ(data_.size(), readChunk(TargetSelectionMode::TailTarget));
  EXPECT_EQ(readData_, data_);
}

}  // namespace
}  // namespace hf3fs::storage::client
