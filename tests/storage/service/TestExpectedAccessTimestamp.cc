#include <algorithm>
#include <chrono>
#include <thread>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "common/net/Client.h"
#include "common/serde/Serde.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"
#include "fbs/storage/Service.h"
#include "storage/service/StorageServer.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

class TestMaxAccessTimestamp : public UnitTestFabric, public ::testing::Test {
 protected:
  TestMaxAccessTimestamp()
      : UnitTestFabric(SystemSetupConfig{
            128_KB /*chunkSize*/,
            1 /*numChains*/,
            1 /*numReplicas*/,
            1 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }

  client::StorageClientImpl *storageClientImpl() {
    return dynamic_cast<client::StorageClientImpl *>(storageClient_.get());
  }

  // Helper: perform a write update with the given maxAccessTimestamp.
  // Returns the UpdateOp so callers can inspect the result.
  client::UpdateOp doWriteUpdate(const ChainId &chainId,
                                 const ChunkId &chunkId,
                                 std::vector<uint8_t> &chunkData,
                                 client::IOBuffer &ioBuffer,
                                 uint64_t maxAccessTimestamp,
                                 const ETag &expectedTag = "",
                                 const ETag &desiredTag = "") {
    auto *impl = storageClientImpl();
    auto updateOp = impl->createWriteUpdate(chainId,
                                            chunkId,
                                            0 /*offset*/,
                                            chunkData.size() /*length*/,
                                            setupConfig_.chunk_size() /*chunkSize*/,
                                            &chunkData[0],
                                            &ioBuffer,
                                            {} /*flags*/,
                                            expectedTag,
                                            desiredTag,
                                            std::nullopt /*checksum*/,
                                            maxAccessTimestamp);
    auto multiUpdate = impl->createMultiUpdateIO({&updateOp, 1});
    folly::coro::blockingWait(impl->batchMultiUpdate({&multiUpdate, 1}, flat::UserInfo(), client::WriteOptions()));
    return updateOp;
  }

  // Helper: query the chunk metadata and return the accessTimestamp raw value.
  uint64_t queryAccessTimestamp(const ChainId &chainId, const ChunkId &chunkId) {
    QueryChunkReq req;
    req.chainId = chainId;
    req.chunkId = chunkId;
    auto result = folly::coro::blockingWait(storageClient_->queryChunk(req));
    EXPECT_TRUE(result.hasValue());
    EXPECT_FALSE(result->empty());
    auto &rsp = result->front();
    EXPECT_TRUE(rsp.hasValue());
    EXPECT_TRUE(rsp->meta.hasValue());
    return rsp->meta->accessTimestamp.raw();
  }
};

// Test 1: maxAccessTimestamp = 0 should bypass the check and always succeed.
TEST_F(TestMaxAccessTimestamp, ZeroBypassesCheck) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1, 1);

  std::vector<uint8_t> chunkData(4_KB, 0xAA);
  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  // First write to create the chunk (maxAccessTimestamp = 0).
  auto op1 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/0);
  ASSERT_OK(op1.result.lengthInfo);
  ASSERT_EQ(chunkData.size(), *op1.result.lengthInfo);

  // Second write with maxAccessTimestamp = 0 should also succeed (no validation).
  std::fill(chunkData.begin(), chunkData.end(), 0xBB);
  auto op2 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/0);
  ASSERT_OK(op2.result.lengthInfo);
  ASSERT_EQ(chunkData.size(), *op2.result.lengthInfo);
}

// Test 2: maxAccessTimestamp equal to the chunk's current access_timestamp should succeed
// (exact match satisfies the <= bound on both components).
TEST_F(TestMaxAccessTimestamp, ExactMatchSucceeds) {
  auto chainId = firstChainId_;
  ChunkId chunkId(2, 2);

  std::vector<uint8_t> chunkData(4_KB, 0xCC);
  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  // First write to create the chunk.
  auto op1 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/0);
  ASSERT_OK(op1.result.lengthInfo);

  // Query the chunk to get the current accessTimestamp.
  auto currentTs = queryAccessTimestamp(chainId, chunkId);

  // Second write with maxAccessTimestamp equal to the current timestamp should succeed:
  // both primary_ts and secondary_ts satisfy the <= bound.
  std::fill(chunkData.begin(), chunkData.end(), 0xDD);
  auto op2 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/currentTs);
  ASSERT_OK(op2.result.lengthInfo);
  ASSERT_EQ(chunkData.size(), *op2.result.lengthInfo);
}

// Test 3: maxAccessTimestamp with a generous upper bound (all-ones) should always succeed,
// because any real timestamp satisfies primary_ts <= UINT32_MAX and secondary_ts <= UINT32_MAX.
TEST_F(TestMaxAccessTimestamp, GenerousBoundSucceeds) {
  auto chainId = firstChainId_;
  ChunkId chunkId(3, 3);

  std::vector<uint8_t> chunkData(4_KB, 0xEE);
  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  // First write to create the chunk.
  auto op1 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/0);
  ASSERT_OK(op1.result.lengthInfo);

  // Use the maximum possible timestamp as the bound: both components are UINT32_MAX.
  uint64_t generousMax = std::numeric_limits<uint64_t>::max();
  std::fill(chunkData.begin(), chunkData.end(), 0xFF);
  auto op2 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/generousMax);
  ASSERT_OK(op2.result.lengthInfo);
  ASSERT_EQ(chunkData.size(), *op2.result.lengthInfo);
}

// Test 4: maxAccessTimestamp whose primary_ts component is 0 while the chunk's primary_ts is
// non-zero should return ChunkETagMismatch (primary_ts > max.primary_ts violation).
TEST_F(TestMaxAccessTimestamp, TooSmallPrimaryTsReturnsETagMismatch) {
  auto chainId = firstChainId_;
  ChunkId chunkId(4, 4);

  std::vector<uint8_t> chunkData(4_KB, 0xA1);
  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  // First write to create the chunk and advance its access_timestamp.
  auto op1 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/0);
  ASSERT_OK(op1.result.lengthInfo);

  auto currentTs = queryAccessTimestamp(chainId, chunkId);
  uint32_t primaryTs = static_cast<uint32_t>(currentTs >> 32);

  if (primaryTs == 0) {
    GTEST_SKIP() << "primary_ts is 0; cannot test primary_ts > bound";
  }

  // Construct a maxAccessTimestamp whose primary_ts = 0 (< primaryTs),
  // but secondary_ts is very generous (UINT32_MAX).
  uint64_t tooSmallPrimary = (uint64_t{0} << 32) | uint64_t{0xFFFFFFFFu};

  std::fill(chunkData.begin(), chunkData.end(), 0xA2);
  auto op2 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/tooSmallPrimary);
  ASSERT_FALSE(op2.result.lengthInfo.hasValue());
  ASSERT_EQ(op2.statusCode(), StorageClientCode::kChunkAccessTimestampMismatch);
}

// Test 5: maxAccessTimestamp whose secondary_ts component is 0 while the chunk's secondary_ts
// is non-zero should return ChunkETagMismatch (secondary_ts > max.secondary_ts violation).
TEST_F(TestMaxAccessTimestamp, TooSmallSecondaryTsReturnsETagMismatch) {
  auto chainId = firstChainId_;
  ChunkId chunkId(5, 5);

  std::vector<uint8_t> chunkData(4_KB, 0xB1);
  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  auto op1 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/0);
  ASSERT_OK(op1.result.lengthInfo);

  auto currentTs = queryAccessTimestamp(chainId, chunkId);
  uint32_t secondaryTs = static_cast<uint32_t>(currentTs & 0xFFFFFFFFu);

  if (secondaryTs == 0) {
    GTEST_SKIP() << "access_timestamp.secondary_ts is 0; cannot test secondary_ts > bound";
  }

  // Construct a maxAccessTimestamp: primary_ts = UINT32_MAX (generous), secondary_ts = 0.
  uint64_t tooSmallSecondary = (uint64_t{0xFFFFFFFFu} << 32) | uint64_t{0};

  std::fill(chunkData.begin(), chunkData.end(), 0xB2);
  auto op2 = doWriteUpdate(chainId, chunkId, chunkData, ioBuffer, /*maxAccessTimestamp=*/tooSmallSecondary);
  ASSERT_FALSE(op2.result.lengthInfo.hasValue());
  ASSERT_EQ(op2.statusCode(), StorageClientCode::kChunkAccessTimestampMismatch);
}

}  // namespace
}  // namespace hf3fs::storage
