#include <cstring>
#include <fmt/format.h>
#include <folly/hash/Checksum.h>
#include <gtest/gtest.h>
#include <numeric>
#include <string>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChunkFooter.h"
#include "client/blob_kv/PackEngine.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::blob_kv {
namespace {

/// Batch logical timestamp stamped into footers by fillChunk in these tests.
constexpr uint64_t kTestTsUs = 1'760'000'000'000'000ull;
const Uuid kTestTable = Uuid::from(1, 0);

/// Helper: create a PutReq with known data pattern.
PutReq makePutReq(const std::string &key, size_t size, uint8_t fillByte = 0xAB) {
  auto *data = new uint8_t[size];
  std::memset(data, fillByte, size);
  return PutReq{.key = key, .data = data, .size = size};
}

/// Helper: free PutReq data allocated by makePutReq.
void freePutReqs(std::vector<PutReq> &reqs) {
  for (auto &r : reqs) {
    delete[] r.data;
  }
}

class BlobKvPackEngineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Default: 16MiB chunks, 128KiB footer
    config_.set_chunk_size(16 * 1024 * 1024);
    config_.set_footer_reserved(128 * 1024);
  }

  void TearDown() override { freePutReqs(reqs_); }

  net::RDMABuf allocBuf() { return net::RDMABuf::allocate(config_.chunk_size()); }

  static std::vector<const PhysicalChunkPlan *> physicalChunks(const PackPlan &plan) {
    std::vector<const PhysicalChunkPlan *> chunks;
    for (const auto &group : plan.writeGroups) {
      for (const auto &chunk : group.chunks) chunks.push_back(&chunk);
    }
    return chunks;
  }

  static std::vector<size_t> reqIndices(const PhysicalChunkPlan &chunk) {
    std::vector<size_t> indices;
    indices.reserve(chunk.entries.size());
    for (const auto &entry : chunk.entries) indices.push_back(entry.reqIndex);
    return indices;
  }

  static std::vector<const WriteGroupPlan *> groupsWithShape(const PackPlan &plan, WriteGroupShape shape) {
    std::vector<const WriteGroupPlan *> groups;
    for (const auto &group : plan.writeGroups) {
      if (group.shape == shape) groups.push_back(&group);
    }
    return groups;
  }

  /// Fill every chunk in the plan with a fresh buffer.
  std::vector<PackedChunk> fillAll(PackEngine &engine, const PackPlan &plan) {
    std::vector<PackedChunk> chunks;
    for (auto *chunk : physicalChunks(plan)) {
      auto filled = engine.fillChunk(kTestTable, reqs_, *chunk, kTestTsUs, allocBuf());
      EXPECT_TRUE(filled.hasValue());
      chunks.push_back(std::move(*filled));
    }
    return chunks;
  }

  TableConfig config_;
  std::vector<PutReq> reqs_;
};

TEST(BlobKvConfigTest, RejectsFooterBudgetSmallerThanTrailer) {
  TableConfig config;
  config.set_footer_reserved(ChunkFooter::TRAILER_SIZE - 1);

  auto result = config.overallValidate();
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), StatusCode::kConfigValidateFailed);
}

TEST(BlobKvPackEngineBounds, AllocationRecordMaxSizeIsTight) {
  // Multipart groups have one entry per chunk and at most UINT16_MAX parts (planPack rejects more); a packed group
  // has one chunk with entries bounded by its Footer.
  const std::pair<size_t, size_t> shapes[] = {{1, 1},
                                              {1, kMaxAllocationEntryLengths},
                                              {1, 5000},
                                              {2, 2},
                                              {UINT16_MAX, UINT16_MAX}};
  for (const auto &[chunks, entries] : shapes) {
    SCOPED_TRACE(fmt::format("chunks={} entries={}", chunks, entries));
    // Every field a writer fills, closed, at its widest value.
    PendingRecord record;
    record.kind = PendingKind::kAllocation;
    record.checkMode = PendingCheckMode::kHintKeysFirst;
    record.createTimestampUs = UINT64_MAX;
    record.chunkChainTableId = UINT32_MAX;
    record.chunkChainTableVersion = UINT32_MAX;
    record.outcome = AllocationOutcome{};
    auto &outcome = *record.outcome;
    for (size_t c = 0; c < chunks; ++c) {
      record.chunkUuids.push_back(std::string(Uuid::random().asStringView()));
      record.blobLengths.push_back(Varint32(UINT32_MAX));
      record.footerLengths.push_back(Varint32(UINT32_MAX));
      outcome.entryCounts.push_back(static_cast<uint32_t>(entries / chunks));
    }
    const bool withLengths = entries <= kMaxAllocationEntryLengths;
    if (withLengths) outcome.entryLengths.assign(entries, UINT32_MAX);
    outcome.unpublishedBitmap.assign((entries + 63) / 64, UINT64_MAX);
    outcome.publishedKeys = UINT32_MAX;
    outcome.publishedBytes = UINT64_MAX;
    const size_t actual = serde::serialize(record).size();
    const size_t bound = allocationRecordMaxSize(chunks, entries);
    EXPECT_GE(bound, actual);
    // Varints the bound counts at full width: both struct lengths, two route ids, each chunk's blob and footer
    // length, and the outcome's three array counts. Each can be at most 4 bytes wider than its actual encoding. The
    // bound also counts entryLengths for groups too large to carry them.
    constexpr size_t kMaxVarintSlack = 4;
    const size_t fullWidthVarints = 2 + 2 + 2 * chunks + 3;
    const size_t missingLengths = withLengths ? 0 : kMaxAllocationEntryLengths * sizeof(uint32_t);
    EXPECT_LE(bound - actual, kMaxVarintSlack * fullWidthVarints + missingLengths);
  }
}

TEST_F(BlobKvPackEngineTest, DuplicateKeysOnlyPlanLastOccurrence) {
  const uint8_t dummy = 0;
  const PutReq pair[] = {{.key = "a", .data = &dummy, .size = 1}, {.key = "b", .data = &dummy, .size = 1}};
  for (size_t count = 0; count <= 2; ++count) {
    EXPECT_TRUE(PackEngine(config_).planPack(kTestTable, {pair, count}, false).superseded.empty());
  }
  const PutReq duplicates[] = {{.key = "a", .data = &dummy, .size = 1}, {.key = "a", .data = &dummy, .size = 2}};
  EXPECT_EQ(PackEngine(config_).planPack(kTestTable, duplicates, false).superseded,
            (std::vector<std::pair<size_t, size_t>>{{0, 1}}));
  const std::string binaryKey("\0\xff", 2);
  const uint64_t capacity = config_.chunkDataCapacity();
  for (uint64_t finalSize : {uint64_t(0), uint64_t(128), capacity + 1}) {
    const PutReq requests[] = {{.key = binaryKey, .data = &dummy, .size = capacity + 1},
                               {.key = "", .data = &dummy, .size = 32},
                               {.key = binaryKey, .data = &dummy, .size = finalSize},
                               {.key = "", .data = &dummy, .size = 16}};
    auto plan = PackEngine(config_).planPack(kTestTable, requests, false);
    EXPECT_EQ(plan.superseded, (std::vector<std::pair<size_t, size_t>>{{0, 2}, {1, 3}}));
    EXPECT_TRUE(plan.rejected.empty());
    for (auto index : plan.inlineIndices) EXPECT_EQ(index, 2);
    for (const auto &group : plan.writeGroups) {
      for (const auto &chunk : group.chunks) {
        for (const auto &entry : chunk.entries) EXPECT_GE(entry.reqIndex, 2);
      }
    }
  }
}

TEST(BlobKvConfigTest, AcceptsFooterBudgetAtTrailerSize) {
  TableConfig config;
  config.set_footer_reserved(ChunkFooter::TRAILER_SIZE);

  EXPECT_TRUE(config.overallValidate().hasValue());
}

// config validation requires max_value_size >= chunkDataCapacity: a cap below
// one chunk's data capacity means the large-object path can never trigger — a
// degenerate misconfiguration rejected so configured intent matches
// runtime behaviour. To exercise multi-part with a small
// value, lower chunk_size instead.
TEST(BlobKvConfigTest, RejectsMaxValueSizeBelowChunkCapacity) {
  TableConfig config;
  config.set_max_value_size(8_MB);  // < 16 MiB chunk capacity

  auto result = config.overallValidate();
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), StatusCode::kConfigValidateFailed);
}

// max_value_size >= chunkDataCapacity is accepted; equality is the boundary.
TEST(BlobKvConfigTest, AcceptsMaxValueSizeAtChunkCapacity) {
  TableConfig config;
  config.set_max_value_size(config.chunkDataCapacity());

  EXPECT_TRUE(config.overallValidate().hasValue());
}

TEST(BlobKvConfigTest, KeyMaxMetaChunkSizeCanOnlyBeRaised) {
  TableConfig config;
  EXPECT_EQ(config.key_max_meta_chunk_size(), kMinKeyMaxMetaChunkSize);
  config.set_key_max_meta_chunk_size(kMinKeyMaxMetaChunkSize - 1);
  auto result = config.overallValidate();
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), StatusCode::kConfigValidateFailed);
  config.set_key_max_meta_chunk_size(4 * kMinKeyMaxMetaChunkSize);
  EXPECT_TRUE(config.overallValidate().hasValue());
}

TEST(BlobKvConfigTest, AdaptiveChunkSizeEnabledByDefault) {
  ClientConfig config;
  EXPECT_TRUE(config.adaptive_chunk_size());
  config.set_adaptive_chunk_size(false);
  EXPECT_FALSE(config.adaptive_chunk_size());
  EXPECT_TRUE(config.validate().hasValue());
}

TEST(BlobKvConfigTest, AllocationEntryLengthsLimit) {
  ClientConfig config;
  EXPECT_EQ(config.allocation_entry_lengths_max_entries(), 16);
  for (uint32_t entries : {0u, 16u, kMaxAllocationEntryLengths, kMaxAllocationEntryLengths + 1}) {
    config.set_allocation_entry_lengths_max_entries(entries);
    EXPECT_EQ(config.validate().hasValue(), entries <= kMaxAllocationEntryLengths);
  }
}

TEST(BlobKvConfigTest, RejectsZeroMaxValueSize) {
  TableConfig config;
  config.set_max_value_size(0);

  auto result = config.overallValidate();
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), StatusCode::kConfigValidateFailed);
}

// Validation requires pending_timeout_s to cover max_timeout_us plus the clock
// skew margin (not writer fencing).
TEST(BlobKvConfigTest, RejectsPendingTimeoutBelowMaxTimeoutPlusMargin) {
  ClientConfig config;
  config.set_max_timeout_us(300'000'000);  // 5 min
  config.set_pending_timeout_s(300);       // 5 min < 5 min + 60s margin

  auto result = config.overallValidate();
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), StatusCode::kConfigValidateFailed);
}

TEST(BlobKvConfigTest, RejectsZeroOrInvertedTimeouts) {
  {
    ClientConfig config;
    config.set_default_timeout_us(0);  // unlimited sentinel removed
    EXPECT_TRUE(config.overallValidate().hasError());
  }
  {
    ClientConfig config;
    config.set_default_timeout_us(400'000'000);  // > max_timeout_us
    config.set_max_timeout_us(300'000'000);
    EXPECT_TRUE(config.overallValidate().hasError());
  }
}

TEST(BlobKvConfigTest, RejectsInvalidBatchResourceLimits) {
  TableConfig table;
  {
    ClientConfig config;
    config.set_max_batch_get_count(0);
    EXPECT_TRUE(config.overallValidate().hasError());
  }
  {
    ClientConfig config;
    config.set_max_batch_put_bytes(table.max_value_size() - 1);
    EXPECT_TRUE(validateConfig(table, config).hasError());
  }
  {
    ClientConfig config;
    config.set_max_batch_get_bytes(table.max_value_size() - 1);
    EXPECT_TRUE(validateConfig(table, config).hasError());
  }
  {
    ClientConfig config;
    config.set_chunk_buf_total(table.chunk_size() - 1);
    EXPECT_TRUE(validateConfig(table, config).hasError());
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// Planning
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(BlobKvPackEngineTest, PlanSingleReqOneChunk) {
  reqs_.push_back(makePutReq("hello", 4096));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_TRUE(plan.rejected.empty());
  ASSERT_EQ(reqIndices(*plannedChunks[0]).size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0])[0], 0u);
  EXPECT_EQ(plannedChunks[0]->dataBytes, 4096u);
}

TEST_F(BlobKvPackEngineTest, SealedChunkSizeSharedWithCompaction) {
  PackEngine engine(config_);
  EXPECT_EQ(engine.sealedChunkSize(1, 100, false), config_.chunk_size());
  EXPECT_EQ(engine.sealedChunkSize(1, 100, true), uint64_t(64_KB));
  EXPECT_EQ(engine.sealedChunkSize(uint64_t(64_KB), 1, true), uint64_t(128_KB));
  EXPECT_EQ(engine.sealedChunkSize(config_.chunkDataCapacity(), config_.footer_reserved(), true), config_.chunk_size());
}

TEST_F(BlobKvPackEngineTest, AdaptiveLengthsIncludeActualFooterAndAllNineClasses) {
  PackEngine engine(config_);
  const uint8_t dummy = 0;
  const size_t footerBytes =
      ChunkFooter::bodyFixedWireSize(16) + ChunkFooter::TRAILER_SIZE + ChunkFooter::entryWireSize(3, 2, false);
  for (uint64_t size = 64_KB; size <= uint64_t(16_MB); size *= 2) {
    const uint64_t payload = std::min(size - footerBytes, config_.chunkDataCapacity());
    const PutReq request{.key = "key", .data = &dummy, .size = payload};
    auto plan = engine.planPack(kTestTable, {&request, 1}, true);
    ASSERT_TRUE(plan.rejected.empty());
    ASSERT_EQ(plan.writeGroups.size(), 1);
    const auto &chunk = plan.writeGroups.front().chunks.front();
    EXPECT_EQ(chunk.chunkSize, size);
    EXPECT_EQ(chunk.footerBytes, footerBytes);
    if (size < uint64_t(16_MB)) {
      auto larger = request;
      ++larger.size;
      auto overflow = engine.planPack(kTestTable, {&larger, 1}, true);
      ASSERT_TRUE(overflow.rejected.empty());
      EXPECT_EQ(overflow.writeGroups.front().chunks.front().chunkSize, size * 2);
    }
  }
  reqs_.push_back(makePutReq("key", 200 * 1024));
  auto plan = engine.planPack(kTestTable, reqs_, true);
  EXPECT_EQ(plan.writeGroups.front().chunks.front().chunkSize, uint64_t(256_KB));
  auto chunks = fillAll(engine, plan);
  auto &chunk = chunks.front();
  auto footer = ChunkFooter::deserializeFromTail(chunk.buf.ptr(), chunk.chunkSize);
  ASSERT_TRUE(footer.hasValue());
  EXPECT_EQ(footer->wireSize(), footerBytes);
  EXPECT_EQ(footer->entries.front().size, reqs_.front().size);
  EXPECT_EQ(engine.planPack(kTestTable, reqs_, false).writeGroups.front().chunks.front().chunkSize, uint64_t(16_MB));
}

TEST_F(BlobKvPackEngineTest, AdaptiveMultipartTailAndAllocationLengths) {
  PackEngine engine(config_);
  reqs_.push_back(makePutReq("large", config_.chunkDataCapacity() + 1024));
  auto plan = engine.planPack(kTestTable, reqs_, true);
  ASSERT_TRUE(plan.rejected.empty());
  ASSERT_EQ(plan.writeGroups.size(), 1);
  const auto &group = plan.writeGroups.front();
  ASSERT_EQ(group.chunks.size(), 2);
  EXPECT_EQ(group.chunks[0].chunkSize, uint64_t(16_MB));
  EXPECT_EQ(group.chunks[1].chunkSize, uint64_t(64_KB));
  auto pending = group.buildPendingRecord(1, flat::ChainTableId(1), flat::ChainTableVersion(1));
  auto decoded = deserializePendingRecord(serde::serialize(pending));
  ASSERT_TRUE(decoded.hasValue());
  ASSERT_EQ(decoded->blobLengths.size(), group.chunks.size());
  ASSERT_EQ(decoded->footerLengths.size(), group.chunks.size());
  auto chunks = fillAll(engine, plan);
  for (size_t i = 0; i < chunks.size(); ++i) {
    EXPECT_EQ(uint32_t(decoded->blobLengths[i]), chunks[i].chunkSize);
    auto footer = ChunkFooter::deserializeFromTail(chunks[i].buf.ptr(), chunks[i].chunkSize);
    ASSERT_TRUE(footer.hasValue());
    EXPECT_EQ(uint32_t(decoded->footerLengths[i]), footer->wireSize());
    EXPECT_EQ(footer->entries.front().partIndex, i);
    EXPECT_EQ(footer->entries.front().partCount, 2);
  }
}

TEST_F(BlobKvPackEngineTest, ClosedOutcomeNumbersEntriesInFooterOrder) {
  PackEngine engine(config_);
  for (auto size : {10, 20, 30}) reqs_.push_back(makePutReq(fmt::format("k{}", size), size));
  reqs_.push_back(makePutReq("large", config_.chunkDataCapacity() + 1));
  auto plan = engine.planPack(kTestTable, reqs_, true);
  ASSERT_EQ(plan.writeGroups.size(), 2);
  const auto &packed = plan.writeGroups[0];
  const auto &multipart = plan.writeGroups[1];
  ASSERT_EQ(multipart.shape, WriteGroupShape::kMultipart);
  using enum Publication;

  auto outcome = packed.buildOutcome(std::vector{kPublished, kUnpublished, kPublished, kUncertain}, 16);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_TRUE(validateAllocationOutcome(*outcome, 1).hasValue());
  EXPECT_EQ(outcome->entryCounts, std::vector<uint32_t>{3});
  EXPECT_EQ(outcome->entryLengths, (std::vector<uint32_t>{10, 20, 30}));
  EXPECT_EQ(outcome->unpublishedBitmap, std::vector<uint64_t>{0b010});
  EXPECT_EQ(uint32_t(outcome->publishedKeys), 2);
  EXPECT_EQ(uint64_t(outcome->publishedBytes), 40);
  // Entry k is the Footer's k-th entry.
  auto chunks = fillAll(engine, plan);
  auto footer = ChunkFooter::deserializeFromTail(chunks[0].buf.ptr(), chunks[0].chunkSize);
  ASSERT_TRUE(footer.hasValue());
  for (size_t k = 0; k < footer->entries.size(); ++k) EXPECT_EQ(footer->entries[k].size, outcome->entryLengths[k]);
  // Lengths only for groups within the limit; an uncertain request leaves the group open.
  EXPECT_TRUE(
      packed.buildOutcome(std::vector{kPublished, kPublished, kPublished, kUncertain}, 2)->entryLengths.empty());
  EXPECT_FALSE(packed.buildOutcome(std::vector{kPublished, kUncertain, kPublished, kPublished}, 16).has_value());

  // A multipart key counts once, and its parts share its result.
  auto published = multipart.buildOutcome(std::vector{kUncertain, kUncertain, kUncertain, kPublished}, 16);
  ASSERT_TRUE(published.has_value());
  EXPECT_TRUE(validateAllocationOutcome(*published, 2).hasValue());
  EXPECT_EQ(published->entryCounts, (std::vector<uint32_t>{1, 1}));
  EXPECT_TRUE(published->unpublishedBitmap.empty());
  EXPECT_EQ(uint32_t(published->publishedKeys), 1);
  EXPECT_EQ(uint64_t(published->publishedBytes), reqs_[3].size);
  auto unpublished = multipart.buildOutcome(std::vector{kUncertain, kUncertain, kUncertain, kUnpublished}, 16);
  ASSERT_TRUE(unpublished.has_value());
  EXPECT_TRUE(validateAllocationOutcome(*unpublished, 2).hasValue());
  EXPECT_EQ(unpublished->unpublishedBitmap, std::vector<uint64_t>{0b11});
  EXPECT_EQ(uint32_t(unpublished->publishedKeys), 0);
}

TEST_F(BlobKvPackEngineTest, AdaptivePackingStillTargetsLargeBatches) {
  PackEngine engine(config_);
  const uint8_t dummy = 0;
  const PutReq requests[] = {{.key = "a", .data = &dummy, .size = 40 * 1024},
                             {.key = "b", .data = &dummy, .size = 40 * 1024}};
  auto plan = engine.planPack(kTestTable, requests, true);
  ASSERT_EQ(plan.writeGroups.size(), 1);
  const auto &chunk = plan.writeGroups.front().chunks.front();
  EXPECT_EQ(chunk.chunkSize, uint64_t(128_KB));
  EXPECT_EQ(chunk.entries.size(), 2);
}

TEST_F(BlobKvPackEngineTest, PlanMultiReqOneChunk) {
  reqs_.push_back(makePutReq("a", 1000));
  reqs_.push_back(makePutReq("b", 2000));
  reqs_.push_back(makePutReq("c", 3000));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{0, 1, 2}));
  EXPECT_EQ(plannedChunks[0]->dataBytes, 6000u);
}

TEST_F(BlobKvPackEngineTest, PlanSpillsToTwoChunksByDataCapacity) {
  // Two blobs each > half capacity → must spill to second chunk.
  uint64_t halfCap = config_.chunkDataCapacity() / 2 + 1;
  reqs_.push_back(makePutReq("a", halfCap));
  reqs_.push_back(makePutReq("b", halfCap));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 2u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{0}));
  EXPECT_EQ(reqIndices(*plannedChunks[1]), (std::vector<size_t>{1}));
}

TEST_F(BlobKvPackEngineTest, PlanSealsChunkByFooterCapacity) {
  config_.set_key_max_meta_chunk_size(256 * 1024);
  // Many tiny blobs: footer budget fills up long before the data region does.
  // With 100B keys, entry wire size = 2 + 100 + 8 + 8 + 4 + 2 (empty tags) = 124B →
  // ~1056 entries fit in the 128KiB footer budget. 1200 tiny blobs → 2 chunks.
  const size_t numReqs = 1200;
  for (size_t i = 0; i < numReqs; i++) {
    reqs_.push_back(makePutReq(fmt::format("{:0>100}", i), 16));
  }

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 2u);
  EXPECT_TRUE(plan.rejected.empty());
  EXPECT_EQ(reqIndices(*plannedChunks[0]).size() + reqIndices(*plannedChunks[1]).size(), numReqs);
  // First chunk sealed by footer budget, not data capacity.
  EXPECT_LT(plannedChunks[0]->dataBytes, config_.chunkDataCapacity());
  EXPECT_GT(plannedChunks[0]->footerBytes + ChunkFooter::entryWireSize(100, ChunkFooter::tagsWireSize({}), false),
            config_.footer_reserved());
  // Footer budget respected on every chunk; chunks are padded to chunk_size.
  for (auto *chunk : plannedChunks) {
    const auto &cp = *chunk;
    EXPECT_LE(cp.footerBytes, config_.footer_reserved());
    EXPECT_EQ(cp.chunkSize, config_.chunk_size());
  }

  // Filled chunks must serialize and round-trip their footers from the tail.
  auto chunks = fillAll(engine, plan);
  for (auto &chunk : chunks) {
    auto footer = ChunkFooter::deserializeFromTail(chunk.buf.ptr(), chunk.chunkSize);
    ASSERT_TRUE(footer.hasValue());
    EXPECT_EQ(footer->entries.size(), chunk.entries.size());
  }
}

TEST_F(BlobKvPackEngineTest, PlanFooterBudgetExactFit) {
  // Leave room for exactly 100 entries with 4-byte keys and no tags.
  const size_t entryBytes = ChunkFooter::entryWireSize(4, ChunkFooter::tagsWireSize({}), false);
  const size_t exactBudget =
      ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE + 100 * entryBytes;
  config_.set_footer_reserved(exactBudget);

  for (size_t i = 0; i < 101; i++) {
    reqs_.push_back(makePutReq(fmt::format("{:0>4}", i), 1));
  }

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 2u);
  EXPECT_TRUE(plan.rejected.empty());
  // Entry 100 fits exactly (footerUsed == budget, not >); entry 101 spills.
  EXPECT_EQ(reqIndices(*plannedChunks[0]).size(), 100u);
  EXPECT_EQ(plannedChunks[0]->footerBytes, exactBudget);
  EXPECT_EQ(plannedChunks[0]->dataBytes, 100u);
  EXPECT_EQ(reqIndices(*plannedChunks[1]).size(), 1u);

  // The exactly-full footer must still serialize into the padded chunk and
  // round-trip from the tail (footer ends exactly at chunk_size).
  auto chunks = fillAll(engine, plan);
  ASSERT_EQ(chunks.size(), 2u);
  EXPECT_EQ(chunks[0].chunkSize, config_.chunk_size());
  auto footer = ChunkFooter::deserializeFromTail(chunks[0].buf.ptr(), chunks[0].chunkSize);
  ASSERT_TRUE(footer.hasValue());
  ASSERT_EQ(footer->entries.size(), 100u);
  EXPECT_EQ(footer->entries[99].key, "0099");
  EXPECT_EQ(footer->entries[99].offset, 99u);
  EXPECT_EQ(footer->entries[99].size, 1u);
}

TEST_F(BlobKvPackEngineTest, PlanEmptyReqs) {
  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, std::span<const PutReq>{}, false);
  auto plannedChunks = physicalChunks(plan);
  EXPECT_TRUE(plannedChunks.empty());
  EXPECT_TRUE(plan.rejected.empty());
}

// ─────────────────────────────────────────────────────────────────────────────
// Rejection (terminal per-request errors, known without any buffer)
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(BlobKvPackEngineTest, OversizedValueIsRoutedToLarge) {
  reqs_.push_back(makePutReq("huge", config_.chunkDataCapacity() + 1));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  EXPECT_EQ(plannedChunks.size(), 2u);
  EXPECT_TRUE(plan.rejected.empty());
  auto multipartGroups = groupsWithShape(plan, WriteGroupShape::kMultipart);
  ASSERT_EQ(multipartGroups.size(), 1u);
  EXPECT_EQ(multipartGroups[0]->chunks[0].entries[0].reqIndex, 0u);
  EXPECT_EQ(multipartGroups[0]->chunks.size(), 2u);
  for (const auto &chunk : multipartGroups[0]->chunks) {
    EXPECT_LE(chunk.footerBytes, config_.footer_reserved());
  }
}

TEST_F(BlobKvPackEngineTest, OversizedValueDoesNotPoisonBatch) {
  reqs_.push_back(makePutReq("ok1", 1000, 0x11));
  reqs_.push_back(makePutReq("huge", config_.chunkDataCapacity() + 1));
  reqs_.push_back(makePutReq("ok2", 2000, 0x22));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 3u);
  auto packedGroups = groupsWithShape(plan, WriteGroupShape::kPacked);
  ASSERT_EQ(packedGroups.size(), 1u);
  ASSERT_EQ(packedGroups[0]->chunks.size(), 1u);
  EXPECT_EQ(reqIndices(packedGroups[0]->chunks[0]), (std::vector<size_t>{0, 2}));
  EXPECT_TRUE(plan.rejected.empty());
  auto multipartGroups = groupsWithShape(plan, WriteGroupShape::kMultipart);
  ASSERT_EQ(multipartGroups.size(), 1u);
  EXPECT_EQ(multipartGroups[0]->chunks[0].entries[0].reqIndex, 1u);
  ASSERT_EQ(plan.writeGroups.size(), 2u);
  EXPECT_EQ(plan.writeGroups.front().shape, WriteGroupShape::kPacked);
  EXPECT_EQ(plan.writeGroups.back().shape, WriteGroupShape::kMultipart);
}

TEST_F(BlobKvPackEngineTest, WriteGroupBuildsPendingRecord) {
  reqs_.push_back(makePutReq("small", 1024));
  reqs_.push_back(makePutReq("large", config_.chunkDataCapacity() + 1));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  ASSERT_EQ(plan.writeGroups.size(), 2u);

  constexpr uint64_t kTimestamp = 123456;
  const auto kTableId = flat::ChainTableId(17);
  const auto kTableVersion = flat::ChainTableVersion(23);
  for (const auto &group : plan.writeGroups) {
    auto pending = group.buildPendingRecord(kTimestamp, kTableId, kTableVersion);
    EXPECT_EQ(pending.kind, PendingKind::kAllocation);
    EXPECT_EQ(pending.checkMode, PendingCheckMode::kAllKeys);
    EXPECT_TRUE(pending.keys.empty());
    EXPECT_TRUE(deserializePendingRecord(serde::serialize(pending)).hasValue());
    EXPECT_EQ(pending.createTimestampUs, kTimestamp);
    EXPECT_EQ(static_cast<uint32_t>(pending.chunkChainTableId), static_cast<uint32_t>(kTableId));
    EXPECT_EQ(static_cast<uint32_t>(pending.chunkChainTableVersion), static_cast<uint32_t>(kTableVersion));
    ASSERT_EQ(pending.chunkUuids.size(), group.chunks.size());
    for (size_t i = 0; i < group.chunks.size(); ++i) {
      EXPECT_EQ(pending.chunkUuids[i], group.chunks[i].chunkUuid.asStringView());
    }
  }
}

TEST_F(BlobKvPackEngineTest, AllocationOmitsKeysIncludingEmptyBinaryAndRepeated) {
  reqs_.push_back(makePutReq("", 1));
  reqs_.push_back(makePutReq(std::string("a\0b", 3), 1));
  reqs_.push_back(makePutReq("", 1));
  reqs_.push_back(makePutReq("last", 1));
  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  ASSERT_EQ(plan.writeGroups.size(), 1u);
  const auto &group = plan.writeGroups[0];
  auto pending = group.buildPendingRecord(123, flat::ChainTableId(1), flat::ChainTableVersion(1));
  EXPECT_TRUE(pending.keys.empty());
  EXPECT_EQ(group.chunks[0].entries.size(), 3);
  EXPECT_EQ(plan.superseded, (std::vector<std::pair<size_t, size_t>>{{0, 2}}));
  EXPECT_TRUE(validatePendingRecord(pending).hasValue());
}

TEST_F(BlobKvPackEngineTest, PackedAllocationStaysInlineWithoutSplittingForKeys) {
  config_.set_key_max_meta_chunk_size(kInlineValueMaxSize);
  for (size_t i = 0; i < 100; ++i) {
    reqs_.push_back(makePutReq(fmt::format("{:0128d}", i), 1));
  }
  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  ASSERT_TRUE(plan.rejected.empty());
  ASSERT_EQ(plan.writeGroups.size(), 1u);
  for (const auto &group : plan.writeGroups) {
    auto pending =
        group.buildPendingRecord(UINT64_MAX, flat::ChainTableId(UINT32_MAX), flat::ChainTableVersion(UINT32_MAX));
    EXPECT_LE(serde::serialize(pending).size(), config_.key_max_meta_chunk_size());
    ASSERT_TRUE(validatePendingRecord(pending).hasValue());
    EXPECT_TRUE(pending.keys.empty());
    EXPECT_EQ(group.chunks[0].entries.size(), reqs_.size());
  }
}

TEST_F(BlobKvPackEngineTest, PendingBudgetRejectsUnstorableUuidListBeforeIo) {
  // Room for a closed packed group of two entries, not for a three-part value.
  const auto smallPendingBudget = static_cast<uint32_t>(allocationRecordMaxSize(1, 2));
  ASSERT_GT(allocationRecordMaxSize(3, 3), smallPendingBudget);
  config_.set_key_max_meta_chunk_size(smallPendingBudget);
  reqs_.push_back(makePutReq(std::string(128, 'k'), 1));
  reqs_.push_back(makePutReq(std::string(128, 'm'), 2 * config_.chunkDataCapacity() + 1));
  reqs_.push_back(makePutReq("ok", 1));
  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 1u);
  ASSERT_EQ(plan.writeGroups.size(), 1u);
  EXPECT_EQ(plan.writeGroups[0].chunks[0].entries.size(), 2u);

  config_.set_key_max_meta_chunk_size(1);
  plan = PackEngine(config_).planPack(kTestTable, reqs_, false);
  EXPECT_EQ(plan.rejected.size(), reqs_.size());
  EXPECT_TRUE(plan.writeGroups.empty());
}

TEST(BlobKvPackEntryTest, BuildsLocationAndSingleLocationKeyRecord) {
  PackEntry entry{
      .reqIndex = 3,
      .offset = 17,
      .size = 4096,
      .crc32c = 0x12345678,
  };
  const auto chunkUuid = Uuid::random();
  const auto tableId = flat::ChainTableId(31);
  const auto tableVersion = flat::ChainTableVersion(37);

  auto location = entry.buildLocation(chunkUuid);
  EXPECT_EQ(location.chunkUuid, chunkUuid.asStringView());
  EXPECT_EQ(static_cast<uint64_t>(location.offset), entry.offset);
  EXPECT_EQ(static_cast<uint64_t>(location.size), entry.size);

  const std::map<std::string, std::string> tags{{"kind", "test"}};
  auto record = entry.buildSingleLocationKeyRecord(chunkUuid, tags, tableId, tableVersion, /*timestamp=*/41);
  ASSERT_EQ(record.locations.size(), 1u);
  EXPECT_EQ(record.locations[0].chunkUuid, chunkUuid.asStringView());
  EXPECT_EQ(record.crc32, entry.crc32c);
  EXPECT_EQ(record.tags, tags);
  EXPECT_EQ(static_cast<uint32_t>(record.chunkChainTableId), static_cast<uint32_t>(tableId));
  EXPECT_EQ(static_cast<uint32_t>(record.chunkChainTableVersion), static_cast<uint32_t>(tableVersion));
  EXPECT_EQ(record.createTimestampUs, 41u);
}

TEST_F(BlobKvPackEngineTest, ValueBeyondMaxValueSizeIsRejected) {
  config_.set_max_value_size(config_.chunkDataCapacity());
  reqs_.push_back(makePutReq("too-huge", config_.max_value_size() + 1));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  EXPECT_TRUE(plannedChunks.empty());
  EXPECT_TRUE(groupsWithShape(plan, WriteGroupShape::kMultipart).empty());
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 0u);
  EXPECT_EQ(plan.rejected[0].status.code(), StatusCode::kInvalidArg);
}

TEST_F(BlobKvPackEngineTest, ZeroSizeValueIsRoutedToZero) {
  reqs_.push_back(makePutReq("empty", 0));
  reqs_.push_back(makePutReq("ok", 100));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{1}));
  EXPECT_TRUE(plan.rejected.empty());
  ASSERT_EQ(plan.inlineIndices.size(), 1u);
  EXPECT_EQ(plan.inlineIndices[0], 0u);
}

TEST_F(BlobKvPackEngineTest, ZeroSizeValueWithOversizedTagsIsRejectedDuringPlanning) {
  reqs_.push_back(makePutReq("empty-oversized-tags", 0));
  reqs_[0].tags = {{"oversized", std::string(config_.key_max_meta_chunk_size(), 't')}};
  reqs_.push_back(makePutReq("empty-ok", 0));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, /*adaptiveChunkSize=*/true);
  EXPECT_TRUE(plan.writeGroups.empty());
  ASSERT_EQ(plan.inlineIndices.size(), 1u);
  EXPECT_EQ(plan.inlineIndices[0], 1u);
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 0u);
  EXPECT_EQ(plan.rejected[0].status.code(), StatusCode::kInvalidArg);
}

TEST_F(BlobKvPackEngineTest, InlineValueRoutingRespectsMetaChunkBudgetAndTags) {
  reqs_.push_back(makePutReq("small-inline", 1024));
  reqs_.push_back(makePutReq("small-big-tags-spills-to-hdd", 3500));
  reqs_[1].tags = {{"tag", std::string(700, 't')}};  // 3500 + ~735 > 4096 -> spills to HDD
  reqs_.push_back(makePutReq("large-hdd", 8192));
  reqs_.push_back(makePutReq("empty", 0));

  config_.set_max_inline_meta_chunk_size(4096);
  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, /*adaptiveChunkSize=*/true);
  EXPECT_TRUE(plan.rejected.empty());
  ASSERT_EQ(plan.inlineIndices.size(), 2u);
  EXPECT_EQ(plan.inlineIndices[0], 0u);
  EXPECT_EQ(plan.inlineIndices[1], 3u);
  ASSERT_EQ(plan.writeGroups.size(), 1u);
  ASSERT_EQ(plan.writeGroups[0].chunks.size(), 1u);
  ASSERT_EQ(plan.writeGroups[0].chunks[0].entries.size(), 2u);
  EXPECT_EQ(plan.writeGroups[0].chunks[0].entries[0].reqIndex, 1u);
  EXPECT_EQ(plan.writeGroups[0].chunks[0].entries[1].reqIndex, 2u);

  // Setting max_inline_meta_chunk_size to 0 routes all non-empty values to HDD.
  TableConfig hddConfig = config_;
  hddConfig.set_max_inline_meta_chunk_size(0);
  auto hddOnly = PackEngine(hddConfig).planPack(kTestTable, reqs_, /*adaptiveChunkSize=*/false);
  EXPECT_TRUE(hddOnly.rejected.empty());
  EXPECT_EQ(hddOnly.inlineIndices, (std::vector<size_t>{3u}));
  ASSERT_EQ(hddOnly.writeGroups.size(), 1u);
  EXPECT_EQ(hddOnly.writeGroups[0].chunks[0].entries.size(), 3u);

  // Non-empty request with null data pointer is rejected with kInvalidArg.
  const PutReq nullReq{.key = "null-data", .data = nullptr, .size = 16};
  auto rejectedNull = engine.planPack(kTestTable, {&nullReq, 1}, /*adaptiveChunkSize=*/true);
  ASSERT_EQ(rejectedNull.rejected.size(), 1u);
  EXPECT_EQ(rejectedNull.rejected[0].status.code(), StatusCode::kInvalidArg);
}

TEST_F(BlobKvPackEngineTest, TableConfigMaxInlineMetaChunkSizeValidation) {
  TableConfig cfg;
  EXPECT_TRUE(cfg.overallValidate().hasValue());

  cfg.set_max_inline_meta_chunk_size(static_cast<uint32_t>(keyRecordMaxSerdeSize({}, /*numLocations=*/0)));
  EXPECT_TRUE(cfg.overallValidate().hasError());

  cfg.set_max_inline_meta_chunk_size(4096);
  EXPECT_TRUE(cfg.overallValidate().hasValue());

  cfg.set_max_inline_meta_chunk_size(cfg.key_max_meta_chunk_size());
  EXPECT_TRUE(cfg.overallValidate().hasValue());

  cfg.set_max_inline_meta_chunk_size(cfg.key_max_meta_chunk_size() + 1);
  EXPECT_TRUE(cfg.overallValidate().hasError());
}

TEST_F(BlobKvPackEngineTest, OverlongKeyIsRejected) {
  std::string longKey(kMaxKeyLen + 1, 'k');
  reqs_.push_back(makePutReq(longKey, 100));
  reqs_.push_back(makePutReq("ok", 100));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{1}));
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 0u);
  EXPECT_EQ(plan.rejected[0].status.code(), StatusCode::kInvalidArg);
}

TEST_F(BlobKvPackEngineTest, CustomMaxKeyLenAcceptsUpTo1024AndRejectsBeyond) {
  TableConfig cfg;
  cfg.set_max_key_len(kMaxKeyLen - 1);
  EXPECT_TRUE(cfg.overallValidate().hasError());
  cfg.set_max_key_len(kMaxConfigurableKeyLen + 1);
  EXPECT_TRUE(cfg.overallValidate().hasError());
  cfg.set_max_key_len(kMaxConfigurableKeyLen);
  EXPECT_TRUE(cfg.overallValidate().hasValue());

  config_.set_max_key_len(kMaxConfigurableKeyLen);
  std::string maxKey(kMaxConfigurableKeyLen, 'a');
  std::string overKey(kMaxConfigurableKeyLen + 1, 'b');
  reqs_.push_back(makePutReq(maxKey, 100));
  reqs_.push_back(makePutReq(overKey, 100));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, /*adaptiveChunkSize=*/true);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{0}));
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 1u);
  EXPECT_EQ(plan.rejected[0].status.code(), StatusCode::kInvalidArg);

  auto chunks = fillAll(engine, plan);
  ASSERT_EQ(chunks.size(), 1u);
  auto footer = ChunkFooter::deserializeFromTail(chunks[0].buf.ptr(), chunks[0].chunkSize);
  ASSERT_TRUE(footer.hasValue()) << footer.error().describe();
  ASSERT_EQ(footer->entries.size(), 1u);
  EXPECT_EQ(footer->entries[0].key, maxKey);
}

TEST_F(BlobKvPackEngineTest, EntryLargerThanFooterBudgetIsRejected) {
  reqs_.push_back(makePutReq("too-large", 100));
  reqs_[0].tags = {{"tag", std::string(128, 'v')}};
  reqs_.push_back(makePutReq("ok", 100));

  const size_t footerBase = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE;
  const size_t okEntryBytes =
      ChunkFooter::entryWireSize(reqs_[1].key.size(), ChunkFooter::tagsWireSize(reqs_[1].tags), false);
  config_.set_footer_reserved(footerBase + okEntryBytes);

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{1}));
  EXPECT_LE(plannedChunks[0]->footerBytes, config_.footer_reserved());
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 0u);
  EXPECT_EQ(plan.rejected[0].status.code(), StatusCode::kInvalidArg);
}

// ─────────────────────────────────────────────────────────────────────────────
// Suffix reuse (cursor execution)
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(BlobKvPackEngineTest, PlanSuffixFillsIndependently) {
  // 3 chunks planned; fill chunk[1] alone (as an executor would after
  // chunk[0] was consumed in an earlier round).
  uint64_t halfCap = config_.chunkDataCapacity() / 2 + 1;
  reqs_.push_back(makePutReq("a", halfCap, 0x11));
  reqs_.push_back(makePutReq("b", halfCap, 0x22));
  reqs_.push_back(makePutReq("c", halfCap, 0x33));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 3u);

  auto filled = engine.fillChunk(kTestTable, reqs_, *plannedChunks[1], kTestTsUs, allocBuf());
  ASSERT_TRUE(filled.hasValue());
  ASSERT_EQ(filled->entries.size(), 1u);
  EXPECT_EQ(reqs_[filled->entries[0].reqIndex].key, "b");
  EXPECT_EQ(filled->entries[0].reqIndex, 1u);
  EXPECT_EQ(filled->buf.ptr()[0], 0x22);
  reqs_.clear();
  auto footer = ChunkFooter::deserializeFromTail(filled->buf.ptr(), filled->chunkSize);
  ASSERT_TRUE(footer.hasValue());
  ASSERT_EQ(footer->entries.size(), 1u);
  EXPECT_EQ(footer->entries[0].key, "b");
}

// ─────────────────────────────────────────────────────────────────────────────
// Filling
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(BlobKvPackEngineTest, FillEntriesAreContiguous) {
  reqs_.push_back(makePutReq("a", 1000, 0x11));
  reqs_.push_back(makePutReq("b", 2000, 0x22));
  reqs_.push_back(makePutReq("c", 3000, 0x33));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);

  auto filled = engine.fillChunk(kTestTable, reqs_, *plannedChunks[0], kTestTsUs, allocBuf());
  ASSERT_TRUE(filled.hasValue());
  ASSERT_EQ(filled->entries.size(), 3u);
  EXPECT_EQ(filled->usedDataBytes, 6000u);
  EXPECT_EQ(filled->entries[0].offset, 0u);
  EXPECT_EQ(filled->entries[1].offset, 1000u);
  EXPECT_EQ(filled->entries[2].offset, 3000u);
}

TEST_F(BlobKvPackEngineTest, DataIntegrity) {
  reqs_.push_back(makePutReq("data1", 512, 0xAA));
  reqs_.push_back(makePutReq("data2", 256, 0xBB));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  auto filled = engine.fillChunk(kTestTable, reqs_, *plannedChunks[0], kTestTsUs, allocBuf());
  ASSERT_TRUE(filled.hasValue());

  // Verify first blob's data
  for (uint64_t i = 0; i < 512; i++) {
    EXPECT_EQ(filled->buf.ptr()[i], 0xAA) << "mismatch at byte " << i;
  }
  // Verify second blob's data
  for (uint64_t i = 0; i < 256; i++) {
    EXPECT_EQ(filled->buf.ptr()[512 + i], 0xBB) << "mismatch at byte " << (512 + i);
  }
}

TEST_F(BlobKvPackEngineTest, CRC32Correctness) {
  reqs_.push_back(makePutReq("crc_test", 128, 0x42));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  auto filled = engine.fillChunk(kTestTable, reqs_, *plannedChunks[0], kTestTsUs, allocBuf());
  ASSERT_TRUE(filled.hasValue());

  std::vector<uint8_t> expected(128, 0x42);
  // Folly is independent of the Rust backend and returns the unfinalized state.
  uint32_t expectedCrc = ~folly::crc32c(expected.data(), expected.size());
  EXPECT_EQ(filled->entries[0].crc32c, expectedCrc);
}

TEST_F(BlobKvPackEngineTest, FooterRoundTrip) {
  reqs_.push_back(makePutReq("key1", 1000, 0x11));
  reqs_.push_back(makePutReq("key2", 2000, 0x22));
  reqs_[0].tags = {{"owner", "alice"}};

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  auto filled = engine.fillChunk(kTestTable, reqs_, *plannedChunks[0], kTestTsUs, allocBuf());
  ASSERT_TRUE(filled.hasValue());

  // Chunk is padded to the fixed chunk_size: data + zero gap + TailRecord
  // footer ending exactly at the chunk_size boundary.
  EXPECT_EQ(filled->chunkSize, config_.chunk_size());

  // The gap between data and footer must be zero-filled.
  const uint64_t footerOffset = filled->chunkSize - plannedChunks[0]->footerBytes;
  for (uint64_t i = filled->usedDataBytes; i < footerOffset; i++) {
    ASSERT_EQ(filled->buf.ptr()[i], 0) << "gap byte " << i << " not zeroed";
  }

  // Read the TailRecord from the chunk tail (reader contract: parse backwards
  // from the committed length).
  auto footer = ChunkFooter::deserializeFromTail(filled->buf.ptr(), filled->chunkSize);
  ASSERT_TRUE(footer.hasValue());

  EXPECT_EQ(footer->tablePrefix, kTestTable.asStringView());
  ASSERT_EQ(footer->entries.size(), 2u);
  EXPECT_EQ(footer->entries[0].key, "key1");
  EXPECT_EQ(footer->entries[0].offset, 0u);
  EXPECT_EQ(footer->entries[0].size, 1000u);
  EXPECT_EQ(footer->entries[0].tags, (std::map<std::string, std::string>{{"owner", "alice"}}));
  EXPECT_EQ(footer->entries[1].key, "key2");
  EXPECT_EQ(footer->entries[1].offset, 1000u);
  EXPECT_EQ(footer->entries[1].size, 2000u);
  EXPECT_TRUE(footer->entries[1].tags.empty());

  // CRC in footer matches entries
  EXPECT_EQ(footer->entries[0].crc32, filled->entries[0].crc32c);
  EXPECT_EQ(footer->entries[1].crc32, filled->entries[1].crc32c);
}

TEST_F(BlobKvPackEngineTest, TagsBoundedByKeyStoreValueBudget) {
  // KeyRecords above the inline threshold are publishable; a single tag value at
  // key_max_meta_chunk_size pushes the estimated KeyRecord past the KeyStore budget.
  reqs_.push_back(makePutReq("non-inline", 100));
  reqs_[0].tags = {{"big", std::string(kInlineValueMaxSize, 'v')}};
  reqs_.push_back(makePutReq("tagged", 100));
  reqs_[1].tags = {{"big", std::string(config_.key_max_meta_chunk_size(), 'v')}};
  reqs_.push_back(makePutReq("ok", 100));

  PackEngine engine(config_);
  auto plan = engine.planPack(kTestTable, reqs_, false);
  auto plannedChunks = physicalChunks(plan);
  ASSERT_EQ(plannedChunks.size(), 1u);
  EXPECT_EQ(reqIndices(*plannedChunks[0]), (std::vector<size_t>{0, 2}));
  ASSERT_EQ(plan.rejected.size(), 1u);
  EXPECT_EQ(plan.rejected[0].reqIndex, 1u);
  EXPECT_EQ(plan.rejected[0].status.code(), StatusCode::kInvalidArg);
}

}  // namespace
}  // namespace hf3fs::blob_kv
