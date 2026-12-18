#include <gtest/gtest.h>
#include <vector>

#include "client/blob_kv/ReadPlanner.h"

namespace hf3fs::blob_kv {

class BlobKvReadSort : public ::testing::Test {
 protected:
  static ReadPartPlan makeRead(uint32_t chainIdVal, std::string_view chunkIdBytes, uint32_t offset, size_t globalIdx) {
    return ReadPartPlan{
        .requestIndex = globalIdx,
        .length = 1024,
        .dataChunkId = ChunkId(chunkIdBytes),
        .chainId = flat::ChainId(chainIdVal),
        .chunkOffset = offset,
    };
  }
};

TEST_F(BlobKvReadSort, SortsByChainFirst) {
  std::vector<ReadPartPlan> reads = {
      makeRead(3, "chunk-a", 0, 0),
      makeRead(1, "chunk-a", 0, 1),
      makeRead(2, "chunk-a", 0, 2),
  };
  sortReadPartsByLocality(reads);
  EXPECT_EQ(reads[0].requestIndex, 1u);  // chainId=1
  EXPECT_EQ(reads[1].requestIndex, 2u);  // chainId=2
  EXPECT_EQ(reads[2].requestIndex, 0u);  // chainId=3
}

TEST_F(BlobKvReadSort, SameChain_SortsByChunkId) {
  std::vector<ReadPartPlan> reads = {
      makeRead(1, "chunk-c", 0, 0),
      makeRead(1, "chunk-a", 0, 1),
      makeRead(1, "chunk-b", 0, 2),
  };
  sortReadPartsByLocality(reads);
  EXPECT_EQ(reads[0].requestIndex, 1u);  // chunk-a
  EXPECT_EQ(reads[1].requestIndex, 2u);  // chunk-b
  EXPECT_EQ(reads[2].requestIndex, 0u);  // chunk-c
}

TEST_F(BlobKvReadSort, SameChainAndChunk_SortsByOffset) {
  std::vector<ReadPartPlan> reads = {
      makeRead(1, "chunk-x", 8000, 0),
      makeRead(1, "chunk-x", 0, 1),
      makeRead(1, "chunk-x", 4000, 2),
  };
  sortReadPartsByLocality(reads);
  EXPECT_EQ(reads[0].requestIndex, 1u);  // offset=0
  EXPECT_EQ(reads[1].requestIndex, 2u);  // offset=4000
  EXPECT_EQ(reads[2].requestIndex, 0u);  // offset=8000
}

TEST_F(BlobKvReadSort, MixedKeys_GroupsByChainThenChunkThenOffset) {
  std::vector<ReadPartPlan> reads = {
      makeRead(2, "chunk-b", 100, 0),
      makeRead(1, "chunk-b", 200, 1),
      makeRead(1, "chunk-a", 300, 2),
      makeRead(2, "chunk-a", 0, 3),
      makeRead(1, "chunk-a", 0, 4),
      makeRead(2, "chunk-b", 0, 5),
  };
  sortReadPartsByLocality(reads);

  // chain1: chunk-a (off 0, 300), chunk-b (off 200)
  // chain2: chunk-a (off 0), chunk-b (off 0, 100)
  ASSERT_EQ(reads.size(), 6u);
  EXPECT_EQ(reads[0].requestIndex, 4u);  // chain=1, chunk-a, off=0
  EXPECT_EQ(reads[1].requestIndex, 2u);  // chain=1, chunk-a, off=300
  EXPECT_EQ(reads[2].requestIndex, 1u);  // chain=1, chunk-b, off=200
  EXPECT_EQ(reads[3].requestIndex, 3u);  // chain=2, chunk-a, off=0
  EXPECT_EQ(reads[4].requestIndex, 5u);  // chain=2, chunk-b, off=0
  EXPECT_EQ(reads[5].requestIndex, 0u);  // chain=2, chunk-b, off=100
}

TEST_F(BlobKvReadSort, EmptyInput) {
  std::vector<ReadPartPlan> reads;
  sortReadPartsByLocality(reads);
  EXPECT_TRUE(reads.empty());
}

TEST_F(BlobKvReadSort, SingleElement) {
  std::vector<ReadPartPlan> reads = {makeRead(5, "only-one", 42, 7)};
  sortReadPartsByLocality(reads);
  EXPECT_EQ(reads[0].requestIndex, 7u);
}

TEST_F(BlobKvReadSort, StableGlobalIdx_AfterSort) {
  std::vector<ReadPartPlan> reads;
  for (size_t i = 0; i < 20; i++) {
    reads.push_back(makeRead(static_cast<uint32_t>(20 - i), "same-chunk", 0, i));
  }
  sortReadPartsByLocality(reads);
  for (size_t i = 0; i < 20; i++) {
    EXPECT_EQ(reads[i].requestIndex, 19 - i) << "at sorted position " << i;
  }
}

}  // namespace hf3fs::blob_kv
