#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

#include "client/blob_kv/ReadPlanner.h"
#include "client/blob_kv/ReadRound.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Crc32c.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvBlobReaderPlanner, AppendSliceReadParts) {
  const Uuid table = Uuid::from(1, 2);
  KeyRecord meta;
  meta.chunkChainTableId = Varint32(2);
  meta.chunkChainTableVersion = Varint32(3);
  const Uuid chunk0 = Uuid::random();
  const Uuid chunk1 = Uuid::random();
  const Uuid chunk2 = Uuid::random();
  meta.locations = {
      {.chunkUuid = chunk0.asString(), .offset = Varint64(128), .size = Varint64(100)},
      {.chunkUuid = chunk1.asString(), .offset = Varint64(0), .size = Varint64(200)},
      {.chunkUuid = chunk2.asString(), .offset = Varint64(64), .size = Varint64(150)},
  };

  ReadBatchRuntime emptyBatch;
  emptyBatch.requests.resize(1);
  appendReadParts(table, /*requestIndex=*/0, meta, /*sliceOffset=*/150, /*sliceLength=*/0, &emptyBatch);
  EXPECT_TRUE(emptyBatch.parts.empty());
  EXPECT_TRUE(emptyBatch.requests[0].partCrc32cs.empty());
  EXPECT_EQ(emptyBatch.requests[0].computeCombinedCrc32c(), 0u);

  ReadBatchRuntime singleBatch;
  singleBatch.requests.resize(1);
  appendReadParts(table, /*requestIndex=*/0, meta, /*sliceOffset=*/20, /*sliceLength=*/50, &singleBatch);
  ASSERT_EQ(singleBatch.parts.size(), 1u);
  ASSERT_EQ(singleBatch.requests[0].partCrc32cs.size(), 1u);
  EXPECT_EQ(singleBatch.parts[0].partIndex, 0u);
  EXPECT_EQ(singleBatch.parts[0].chunkOffset, 148u);
  EXPECT_EQ(singleBatch.parts[0].length, 50u);
  EXPECT_EQ(singleBatch.requests[0].partCrc32cs[0].length, 50u);
  EXPECT_EQ(singleBatch.parts[0].logicalOffset, 0u);
  EXPECT_EQ(singleBatch.parts[0].dataChunkId, makeBlobId(table, chunk0));

  ReadBatchRuntime tailSliceBatch;
  tailSliceBatch.requests.resize(1);
  appendReadParts(table, /*requestIndex=*/0, meta, /*sliceOffset=*/120, /*sliceLength=*/220, &tailSliceBatch);
  ASSERT_EQ(tailSliceBatch.parts.size(), 2u);
  ASSERT_EQ(tailSliceBatch.requests[0].partCrc32cs.size(), 2u);
  EXPECT_EQ(tailSliceBatch.parts[0].partIndex, 0u);
  EXPECT_EQ(tailSliceBatch.parts[0].length, 180u);
  EXPECT_EQ(tailSliceBatch.requests[0].partCrc32cs[0].length, 180u);
  EXPECT_EQ(tailSliceBatch.parts[1].partIndex, 1u);
  EXPECT_EQ(tailSliceBatch.parts[1].length, 40u);
  EXPECT_EQ(tailSliceBatch.requests[0].partCrc32cs[1].length, 40u);

  ReadBatchRuntime multiBatch;
  multiBatch.requests.resize(3);
  appendReadParts(table, /*requestIndex=*/2, meta, /*sliceOffset=*/75, /*sliceLength=*/265, &multiBatch);
  ASSERT_EQ(multiBatch.parts.size(), 3u);
  ASSERT_EQ(multiBatch.requests[2].partCrc32cs.size(), 3u);
  EXPECT_EQ(multiBatch.parts[0].requestIndex, 2u);
  EXPECT_EQ(multiBatch.parts[0].partIndex, 0u);
  EXPECT_EQ(multiBatch.parts[0].chunkOffset, 203u);
  EXPECT_EQ(multiBatch.parts[0].length, 25u);
  EXPECT_EQ(multiBatch.parts[0].logicalOffset, 0u);
  EXPECT_EQ(multiBatch.parts[1].partIndex, 1u);
  EXPECT_EQ(multiBatch.parts[1].chunkOffset, 0u);
  EXPECT_EQ(multiBatch.parts[1].length, 200u);
  EXPECT_EQ(multiBatch.parts[1].logicalOffset, 25u);
  EXPECT_EQ(multiBatch.parts[2].partIndex, 2u);
  EXPECT_EQ(multiBatch.parts[2].chunkOffset, 64u);
  EXPECT_EQ(multiBatch.parts[2].length, 40u);
  EXPECT_EQ(multiBatch.parts[2].logicalOffset, 225u);
  EXPECT_EQ(multiBatch.parts[2].tableId, flat::ChainTableId(2));
  EXPECT_EQ(multiBatch.parts[2].tableVersion, flat::ChainTableVersion(3));
}

TEST(BlobKvBlobReaderPlanner, CallerSpanOutputRoundCommitAndError) {
  const Uuid table = Uuid::from(3, 4);
  std::vector<ReadPartPlan> parts{
      {.requestIndex = 0,
       .partIndex = 1,
       .length = 4,
       .logicalOffset = 6,
       .dataChunkId = makeBlobId(table, Uuid::random()),
       .tableId = {},
       .tableVersion = {},
       .chunkOffset = 0},
      {.requestIndex = 0,
       .partIndex = 0,
       .length = 6,
       .logicalOffset = 0,
       .dataChunkId = makeBlobId(table, Uuid::random()),
       .tableId = {},
       .tableVersion = {},
       .chunkOffset = 0},
  };
  std::vector<ReadBinPlan> bins{
      {.slots = {{.readIndex = 0, .offsetInBuf = 0}, {.readIndex = 1, .offsetInBuf = 4}}, .usedBytes = 10}};
  std::vector<uint8_t> dst(10, 0);
  std::vector<ReadRequestRuntime> requests(1);
  requests[0].logicalSize = dst.size();
  requests[0].attachOutput(dst);
  requests[0].partCrc32cs = {{.length = 6}, {.length = 4}};
  GetResults results(1, std::optional<GetRsp>(std::nullopt));

  std::vector<net::RDMABuf> bufs;
  bufs.push_back(net::RDMABuf::allocate(32));
  auto round = ReadRound::create(parts, bins, std::move(bufs), requests, results);
  ASSERT_TRUE(round) << round.error().describe();
  EXPECT_EQ(requests[0].destination.span().data(), dst.data());
  EXPECT_TRUE(requests[0].destination.isAttached());
  std::memcpy(round->ops()[0].data, "TAIL", 4);
  round->ops()[0].crc32c = crc32c::checksum("TAIL", 4);
  std::memcpy(round->ops()[1].data, "HEADER", 6);
  round->ops()[1].crc32c = crc32c::checksum("HEADER", 6);
  EXPECT_TRUE(round->commit(parts, requests, results).empty());
  EXPECT_EQ(std::string(dst.begin(), dst.end()), "HEADERTAIL");
  EXPECT_EQ(requests[0].computeCombinedCrc32c(), crc32c::checksum("HEADERTAIL", 10));

  std::vector<net::RDMABuf> errBufs;
  errBufs.push_back(net::RDMABuf::allocate(32));
  auto errRound = ReadRound::create(parts, bins, std::move(errBufs), requests, results);
  ASSERT_TRUE(errRound);
  errRound->ops()[0].result = Status(StorageClientCode::kChunkNotFound, "missing");
  errRound->ops()[1].result = Status(StorageClientCode::kTimeout, "timeout");
  auto errCodes = errRound->commit(parts, requests, results);
  EXPECT_EQ(errCodes, (std::vector<status_code_t>{StorageClientCode::kChunkNotFound, StorageClientCode::kTimeout}));
  ASSERT_TRUE(results[0].hasError());
  EXPECT_EQ(results[0].error().code(), StorageClientCode::kChunkNotFound);
}

}  // namespace
}  // namespace hf3fs::blob_kv
