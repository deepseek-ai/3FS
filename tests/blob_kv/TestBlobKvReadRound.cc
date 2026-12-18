#include <cstring>
#include <gtest/gtest.h>
#include <string_view>
#include <vector>

#include "client/blob_kv/ReadRound.h"
#include "common/utils/Crc32c.h"

namespace hf3fs::blob_kv {
namespace {

ReadPartPlan makePart(size_t partIndex, uint64_t logicalOffset) {
  return ReadPartPlan{
      .requestIndex = 0,
      .partIndex = partIndex,
      .length = 3,
      .logicalOffset = logicalOffset,
      .dataChunkId = ChunkId(std::string_view("chunk")),
      .chainId = flat::ChainId(1),
      .chunkOffset = static_cast<uint32_t>(logicalOffset),
  };
}

void executeRound(std::span<const ReadPartPlan> parts,
                  size_t partIndex,
                  std::string_view physicalData,
                  std::vector<ReadRequestRuntime> &requests,
                  GetResults &results) {
  std::vector<ReadBinPlan> bins = {
      ReadBinPlan{.slots = {{.readIndex = partIndex, .offsetInBuf = 0}}, .usedBytes = physicalData.size()},
  };
  std::vector<net::RDMABuf> scratchBuffers;
  scratchBuffers.push_back(net::RDMABuf::allocate(physicalData.size()));

  auto roundResult = ReadRound::create(parts, bins, std::move(scratchBuffers), requests, results);
  ASSERT_TRUE(roundResult.hasValue()) << roundResult.error().describe();
  auto round = std::move(roundResult.value());
  ASSERT_EQ(round.ops().size(), 1u);
  std::memcpy(round.ops()[0].data, physicalData.data(), physicalData.size());
  round.ops()[0].crc32c = crc32c::checksum(physicalData.data(), physicalData.size());
  EXPECT_TRUE(round.commit(parts, requests, results).empty());
}

TEST(BlobKvReadRound, CombinesPartCrc32cInLogicalOrder) {
  // Locality sorting and buffered rounds can commit parts out of logical partIndex order.
  std::vector<ReadPartPlan> parts = {makePart(0, 0), makePart(1, 3)};
  std::vector<ReadRequestRuntime> requests(1);
  requests[0].logicalSize = 6;
  requests[0].partCrc32cs = {{.length = 3}, {.length = 3}};
  GetResults results(1, std::optional<GetRsp>(std::nullopt));

  executeRound(parts, 1, "def", requests, results);
  executeRound(parts, 0, "abc", requests, results);
  EXPECT_EQ(requests[0].computeCombinedCrc32c(), crc32c::checksum("abcdef", 6));
}

TEST(BlobKvReadRound, CommitsScratchIntoOneCrossRoundOutput) {
  std::vector<ReadPartPlan> parts = {makePart(0, 0), makePart(1, 3)};
  std::vector<ReadRequestRuntime> requests(1);
  requests[0].logicalSize = 6;
  requests[0].partCrc32cs = {{.length = 3}, {.length = 3}};
  GetResults results(1, std::optional<GetRsp>(std::nullopt));

  executeRound(parts, 0, "abc", requests, results);
  ASSERT_EQ(requests[0].destination.span().size(), 6u);
  EXPECT_FALSE(requests[0].destination.isAttached());
  EXPECT_EQ(std::string_view(reinterpret_cast<const char *>(requests[0].destination.span().data()), 3), "abc");

  // The first ReadRound and its scratch buffer are gone. The second round
  // commits into the same outer logical assembly.
  executeRound(parts, 1, "def", requests, results);
  const auto committed = requests[0].destination.span();
  EXPECT_EQ(std::string_view(reinterpret_cast<const char *>(committed.data()), committed.size()), "abcdef");
}

TEST(BlobKvReadRound, PreservesFirstLogicalErrorAndCountsAllPhysicalFailures) {
  std::vector<ReadPartPlan> parts = {makePart(0, 0), makePart(1, 3), makePart(0, 0)};
  parts[2].requestIndex = 1;
  std::vector<ReadRequestRuntime> requests(2);
  requests[0].logicalSize = 6;
  requests[1].logicalSize = 3;
  GetResults results(2, std::optional<GetRsp>(std::nullopt));

  {
    std::vector<ReadBinPlan> bins = {
        {.slots = {{.readIndex = 0, .offsetInBuf = 0},
                   {.readIndex = 1, .offsetInBuf = 3},
                   {.readIndex = 2, .offsetInBuf = 6}},
         .usedBytes = 9},
    };
    std::vector<net::RDMABuf> scratch;
    scratch.push_back(net::RDMABuf::allocate(bins[0].usedBytes));
    auto round = ReadRound::create(parts, bins, std::move(scratch), requests, results);
    ASSERT_TRUE(round.hasValue());
    ASSERT_EQ(round->ops().size(), 3u);
    round->ops()[0].result = Status(StatusCode::kDataCorruption, "first part", std::string("details"));
    round->ops()[1].result = Status(StorageClientCode::kTimeout, "second part");
    round->ops()[2].result = Status(StorageClientCode::kChunkNotFound, "other key");

    EXPECT_EQ(round->commit(parts, requests, results),
              (std::vector<status_code_t>{StatusCode::kDataCorruption,
                                          StorageClientCode::kTimeout,
                                          StorageClientCode::kChunkNotFound}));
  }

  ASSERT_TRUE(results[0].hasError());
  EXPECT_EQ(results[0].error().code(), StatusCode::kDataCorruption);
  EXPECT_EQ(results[0].error().message(), "first part");
  ASSERT_TRUE(results[0].error().hasPayload());
  ASSERT_NE(results[0].error().payload<std::string>(), nullptr);
  EXPECT_EQ(*results[0].error().payload<std::string>(), "details");
  ASSERT_TRUE(results[1].hasError());
  EXPECT_EQ(results[1].error().code(), StorageClientCode::kChunkNotFound);
  EXPECT_EQ(results[1].error().message(), "other key");
}

TEST(BlobKvReadRound, BatchFailurePreservesErrorForEveryRequest) {
  std::vector<ReadPartPlan> parts = {makePart(0, 0), makePart(0, 0)};
  parts[1].requestIndex = 1;
  std::vector<ReadRequestRuntime> requests(2);
  for (auto &request : requests) request.logicalSize = 3;
  GetResults results(2, std::optional<GetRsp>(std::nullopt));

  {
    std::vector<ReadBinPlan> bins = {
        {.slots = {{.readIndex = 0, .offsetInBuf = 0}, {.readIndex = 1, .offsetInBuf = 3}}, .usedBytes = 6},
    };
    std::vector<net::RDMABuf> scratch;
    scratch.push_back(net::RDMABuf::allocate(bins[0].usedBytes));
    auto round = ReadRound::create(parts, bins, std::move(scratch), requests, results);
    ASSERT_TRUE(round.hasValue());
    EXPECT_EQ(round->failAll(parts, Status(StorageClientCode::kTimeout, "batch timeout"), results), 2u);
  }

  for (const auto &result : results) {
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(result.error().code(), StorageClientCode::kTimeout);
    EXPECT_EQ(result.error().message(), "batch timeout");
  }
}

}  // namespace
}  // namespace hf3fs::blob_kv
