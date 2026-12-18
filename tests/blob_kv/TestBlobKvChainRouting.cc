#include <fmt/format.h>
#include <folly/hash/SpookyHashV2.h>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChainMapper.h"

namespace hf3fs::blob_kv {
namespace {

const Uuid kTestTable = *decodeTableId("000000000000test");
const Uuid kProdTable = *decodeTableId("000000000000prod");

/// Helper: build a blobId string for testing.
ChunkId makeBlobIdFromCounter(const Uuid &table, int i) {
  auto uuid = Uuid{};
  auto s = fmt::format("{:016d}", i);
  std::memcpy(uuid.data, s.data(), 16);
  return makeBlobId(table, uuid);
}

// ==========================================================================
// T1: Pin test — mapToIndex must produce identical results forever.
//
// WARNING: Changing the hash function in HashV1ChainMapper will break
// existing data (blobs become unreachable).
// ==========================================================================

TEST(BlobKvHashV1PinTest, DeterministicMapping) {
  HashV1ChainMapper mapper;
  constexpr size_t numChains = 100;

  auto h = [](const std::string &s, uint64_t seed = 0) -> uint64_t {
    return folly::hash::SpookyHashV2::Hash64(s.data(), s.size(), seed);
  };

  // Pin seed computation
  EXPECT_EQ(h("test"), 8863621439753653109ULL);
  EXPECT_EQ(h("prod"), 510384627626043250ULL);

  // UUID routing must match the original raw-byte hash.
  auto testChunkId = makeBlobIdFromCounter(kTestTable, 12345);
  auto prodChunkId = makeBlobIdFromCounter(kProdTable, 12345);
  auto idx1 = mapper.mapToIndex(kTestTable, testChunkId, numChains);
  auto idx2 = mapper.mapToIndex(kProdTable, prodChunkId, numChains);
  EXPECT_EQ(idx1, h(testChunkId.data(), h("000000000000test")) % numChains);
  EXPECT_EQ(idx2, h(prodChunkId.data(), h("000000000000prod")) % numChains);

  // Repeated calls produce the same result
  EXPECT_EQ(mapper.mapToIndex(kTestTable, testChunkId, numChains), idx1);
  EXPECT_EQ(mapper.mapToIndex(kTestTable, testChunkId, numChains), idx1);
}

// ==========================================================================
// T2: mapToIndices batch must equal per-element calls
// ==========================================================================

TEST(BlobKvHashV1BatchTest, BatchConsistentWithSingle) {
  HashV1ChainMapper mapper;
  constexpr size_t numChains = 200;
  const auto table = *decodeTableId("000000batch_test");

  std::vector<ChunkId> chunkIds;
  for (int i = 0; i < 50; i++) {
    chunkIds.push_back(makeBlobIdFromCounter(table, i));
  }

  // Single-element reference
  std::vector<size_t> expected;
  expected.reserve(chunkIds.size());
  for (auto &cid : chunkIds) {
    expected.push_back(mapper.mapToIndex(table, cid, numChains));
  }

  // Batch call
  std::vector<size_t> batchOut(chunkIds.size());
  mapper.mapToIndices(table, chunkIds, numChains, batchOut);
  EXPECT_EQ(expected, batchOut);
}

TEST(BlobKvHashV1BatchTest, EmptyInput) {
  HashV1ChainMapper mapper;
  std::vector<ChunkId> empty;
  std::vector<size_t> out;
  mapper.mapToIndices(kTestTable, empty, 10, out);
  EXPECT_TRUE(out.empty());
}

// ==========================================================================
// T3: Distribution uniformity (chi-squared)
// ==========================================================================

TEST(BlobKvHashV1DistributionTest, UniformDistribution) {
  HashV1ChainMapper mapper;
  constexpr size_t numChains = 100;
  constexpr int numSamples = 100000;
  const auto table = *decodeTableId("0000000dist_test");

  std::vector<uint32_t> counts(numChains, 0);
  for (int i = 0; i < numSamples; i++) {
    auto idx = mapper.mapToIndex(table, makeBlobIdFromCounter(table, i), numChains);
    ASSERT_LT(idx, numChains);
    counts[idx]++;
  }

  // Chi-squared statistic
  double expected = static_cast<double>(numSamples) / numChains;
  double chiSq = 0.0;
  for (auto c : counts) {
    double diff = static_cast<double>(c) - expected;
    chiSq += (diff * diff) / expected;
  }

  // Critical value for df=99, alpha=0.001 ≈ 148.2
  EXPECT_LT(chiSq, 148.2) << "chi-sq=" << chiSq;

  // No empty bins
  for (size_t i = 0; i < numChains; i++) {
    EXPECT_GT(counts[i], 0u) << "chain " << i << " got zero hits";
  }
}

TEST(BlobKvHashV1DistributionTest, MultiTableIndependence) {
  HashV1ChainMapper mapper;
  constexpr size_t numChains = 50;
  constexpr int numSamples = 10000;
  const auto table1 = *decodeTableId("00000table_alpha");
  const auto table2 = *decodeTableId("000000table_beta");

  std::vector<ChunkId> table1ChunkIds;
  std::vector<ChunkId> table2ChunkIds;
  for (int i = 0; i < numSamples; i++) {
    table1ChunkIds.push_back(makeBlobIdFromCounter(table1, i));
    table2ChunkIds.push_back(makeBlobIdFromCounter(table2, i));
  }

  std::vector<size_t> indicesT1(numSamples), indicesT2(numSamples);
  mapper.mapToIndices(table1, table1ChunkIds, numChains, indicesT1);
  mapper.mapToIndices(table2, table2ChunkIds, numChains, indicesT2);

  // Count same-index collisions. Expected: ~numSamples/numChains = 200.
  int sameCount = 0;
  for (int i = 0; i < numSamples; i++) {
    if (indicesT1[i] == indicesT2[i]) sameCount++;
  }
  EXPECT_GT(sameCount, 100);
  EXPECT_LT(sameCount, 400);
}

// ==========================================================================
// T4: createChainMapper factory
// ==========================================================================

TEST(BlobKvChainMapperFactory, ValidName) {
  auto result = createChainMapper("hash_v1");
  ASSERT_TRUE(result.hasValue());
  auto idx = (*result)->mapToIndex(kTestTable, makeBlobIdFromCounter(kTestTable, 42), 10);
  EXPECT_LT(idx, 10u);
}

TEST(BlobKvChainMapperFactory, InvalidName) { EXPECT_TRUE(createChainMapper("hash_v99").hasError()); }

}  // namespace
}  // namespace hf3fs::blob_kv
