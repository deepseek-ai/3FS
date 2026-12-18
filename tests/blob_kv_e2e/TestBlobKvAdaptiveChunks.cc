#include <atomic>
#include <fmt/core.h>

#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
using namespace blob_kv;
using namespace blob_kv::maintenance;

// Candidate encoding before Blob/Footer lengths were saved.
struct LegacyCandidateRecord {
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(capacityBytes, uint64_t{});
  SERDE_STRUCT_FIELD(offsets, std::vector<Varint64>{});
  SERDE_STRUCT_FIELD(retired, std::vector<uint64_t>{});
  SERDE_STRUCT_FIELD(checkedAtUs, uint64_t{});
  SERDE_STRUCT_FIELD(liveBytes, uint64_t{});
  SERDE_STRUCT_FIELD(observationComplete, bool{false});
  SERDE_STRUCT_FIELD(unreferencedSinceUs, uint64_t{});
};

// Maps the HDD table to EC and writes EC directly: this suite runs on a cluster of its own.
class BlobKvAdaptiveChunksTest : public BlobKvE2EFixture {
 protected:
  static void SetUpTestSuite() {
    stopCluster();
    startCluster();
    if (::testing::Test::HasFatalFailure()) return;
    setupHddEcMapping(flat::ChainTableId{3},
                      /*numTargetsPerDisk=*/3,
                      /*numTargetsPerChain=*/1,
                      {0, 2},
                      /*crGroupSize=*/1,
                      /*dataFragments=*/2,
                      /*parityFragments=*/1);
    chunkStoreCfg_.set_direct_write_ec(true);
  }

  static void TearDownTestSuite() { stopCluster(); }

  void SetUp() override { bkvClientConfig_.set_adaptive_chunk_size(true); }
};

TEST_F(BlobKvAdaptiveChunksTest, MixedCrEcLengthsFootersAndStats) {
  std::vector<std::vector<uint8_t>> values;
  std::vector<GetReq> gets;
  uint64_t capacity = 0, logical = 0;
  // Unclosed Allocations register every chunk, so each Candidate records its lengths.
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kClose);
  for (uint64_t size = 64_KB; size <= uint64_t(16_MB); size *= 2) {
    values.emplace_back(size == uint64_t(64_KB) ? 1024 : size / 2, uint8_t(values.size() + 1));
    gets.push_back({.key = fmt::format("size-{}", size)});
    ASSERT_OK(put(gets.back().key, values.back()));
    capacity += size;
    logical += values.back().size();
  }
  bkvClientConfig_.set_adaptive_chunk_size(false);
  values.emplace_back(100, 'o');
  gets.push_back({.key = "old-fixed"});
  ASSERT_OK(put(gets.back().key, values.back()));
  capacity += bkvConfig_.chunk_size();
  logical += values.back().size();
  bkvClientConfig_.set_adaptive_chunk_size(true);
  // Closed, a fully published multipart group registers nothing.
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  values.emplace_back(bkvConfig_.chunkDataCapacity() + 1024, 'm');
  gets.push_back({.key = "multipart"});
  ASSERT_OK(put(gets.back().key, values.back()));
  capacity += bkvConfig_.chunk_size() + uint64_t(64_KB);
  logical += values.back().size();

  auto pending = scanPending();
  ASSERT_OK(pending);
  std::vector<ChunkId> ids;
  std::vector<ChunkId> candidateIds;
  std::vector<flat::ChainId> chains;
  std::vector<FooterReadLayout> layouts;
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  // The unclosed groups cover all nine sizes and the fixed-size chunk.
  for (const auto &item : pending->items) {
    const auto &record = item.record;
    if (record.outcome) continue;
    ASSERT_EQ(record.blobLengths.size(), record.chunkUuids.size());
    ASSERT_EQ(record.footerLengths.size(), record.chunkUuids.size());
    const auto routing = chunks.mgmtdClient().getRoutingInfo();
    const auto *route =
        ChunkStore::findHistoricalChainTable(routing->raw().get(),
                                             kHddTableId,
                                             flat::ChainTableVersion(uint32_t(record.chunkChainTableVersion)));
    ASSERT_NE(route, nullptr);
    for (size_t i = 0; i < record.chunkUuids.size(); ++i) {
      ids.push_back(makeBlobId(table_, toUuid(record.chunkUuids[i])));
      candidateIds.push_back(candidateId(record.chunkUuids[i]));
      chains.push_back(route->chains[chunks.chainMapper()->mapToIndex(table_, ids.back(), route->chains.size())]);
      layouts.push_back({record.blobLengths[i], record.footerLengths[i]});
    }
  }
  ASSERT_EQ(ids.size(), 10);
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), uint64_t(32_MB));
  std::atomic<size_t> probes{0}, tailBytes{0};
  chunks.TEST_setBeforeBatchRead([&](std::span<const ChunkStore::ReadOpBuf> ops) {
    for (const auto &op : ops) {
      probes += op.length == 0;
      tailBytes += op.length;
    }
  });
  const auto readFooters = [&](std::span<const FooterReadLayout> hints) {
    return folly::coro::blockingWait(batchReadFooters(chunks,
                                                      buffers,
                                                      table_,
                                                      ids,
                                                      chains,
                                                      hints,
                                                      bkvConfig_.chunk_size(),
                                                      bkvConfig_.footer_reserved(),
                                                      {},
                                                      Deadline::fromTimeout(30'000'000)));
  };
  for (bool fast : {false, true}) {
    chunkStoreCfg_.set_read_fast_path(fast);
    probes = tailBytes = 0;
    auto footers = readFooters(layouts);
    ASSERT_OK(footers);
    size_t expectedBytes = 0;
    for (size_t i = 0; i < footers->size(); ++i) {
      ASSERT_TRUE((*footers)[i].status.isOK()) << (*footers)[i].status.describe();
      EXPECT_EQ((*footers)[i].blobLength, layouts[i].blobLength);
      EXPECT_EQ((*footers)[i].footer.wireSize(), layouts[i].footerLength);
      expectedBytes += layouts[i].footerLength;
    }
    EXPECT_EQ(probes, 0);
    EXPECT_EQ(tailBytes, expectedBytes);
    auto lengthsOnly = layouts;
    for (auto &layout : lengthsOnly) layout.footerLength = 0;
    probes = 0;
    footers = readFooters(lengthsOnly);
    ASSERT_OK(footers);
    EXPECT_EQ(probes, 0);
    for (const auto &footer : *footers) ASSERT_TRUE(footer.status.isOK()) << footer.status.describe();
    // Old Pending / Candidate without a layout uses zero-length reads for both CR and EC.
    probes = 0;
    footers = readFooters({});
    ASSERT_OK(footers);
    EXPECT_EQ(probes, ids.size());
    for (const auto &footer : *footers) ASSERT_TRUE(footer.status.isOK()) << footer.status.describe();
    auto read = folly::coro::blockingWait(bkvClient_->batchGet(table_, gets, false, std::nullopt));
    ASSERT_EQ(read.size(), values.size());
    for (size_t i = 0; i < read.size(); ++i) {
      ASSERT_OK(read[i]);
      ASSERT_TRUE(read[i]->has_value());
      EXPECT_EQ((**read[i]).data, values[i]);
    }
  }
  // Well-formed but incorrect hints must fall back, never establish a false empty observation.
  for (bool wrongBlobLength : {false, true}) {
    auto wrong = layouts;
    if (wrongBlobLength)
      wrong.front().blobLength /= 2;
    else
      wrong.front().footerLength = ChunkFooter::TRAILER_SIZE;
    probes = 0;
    auto footers = readFooters(wrong);
    ASSERT_OK(footers);
    EXPECT_EQ(probes, 1);
    for (const auto &footer : *footers) ASSERT_TRUE(footer.status.isOK()) << footer.status.describe();
  }

  CandidatePassOptions passOptions{.mode = CandidatePassOptions::Mode::kCollect};
  passOptions.pendingMinAge = 0_s;
  passOptions.checkInterval = 0_s;
  const auto runPass = [&] {
    probes = tailBytes = 0;
    auto result = folly::coro::blockingWait(
        runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, passOptions, {}, stop_, {}, statsDelta_));
    if (result) EXPECT_EQ(result->skipped, 0);
    return result;
  };
  ASSERT_OK(runPass());
  EXPECT_EQ(probes, 0);
  size_t expectedFooterBytes = 0;
  size_t smallIndex = candidateIds.size();
  for (size_t i = 0; i < candidateIds.size(); ++i) {
    auto candidate = readCandidate(candidateIds[i]);
    ASSERT_OK(candidate);
    EXPECT_EQ(candidate->record.blobLength, layouts[i].blobLength);
    EXPECT_EQ(candidate->record.footerLength, layouts[i].footerLength);
    expectedFooterBytes += layouts[i].footerLength;
    if (candidate->record.blobLength == uint64_t(64_KB)) smallIndex = i;
  }
  passOptions.mode = CandidatePassOptions::Mode::kCheck;
  ASSERT_OK(runPass());
  EXPECT_EQ(probes, 0);
  EXPECT_EQ(tailBytes, expectedFooterBytes);

  // An old-format Candidate probes once, then keeps the lengths confirmed by its matching Footer.
  ASSERT_LT(smallIndex, candidateIds.size());
  auto old = readCandidate(candidateIds[smallIndex]);
  ASSERT_OK(old);
  const auto &record = old->record;
  LegacyCandidateRecord legacy;
  legacy.chainId = record.chainId;
  legacy.chunkChainTableId = record.chunkChainTableId;
  legacy.chunkChainTableVersion = record.chunkChainTableVersion;
  legacy.capacityBytes = record.capacityBytes;
  legacy.offsets = record.offsets;
  legacy.retired = record.retired;
  legacy.checkedAtUs = record.checkedAtUs;
  legacy.liveBytes = record.liveBytes;
  legacy.observationComplete = record.observationComplete;
  legacy.unreferencedSinceUs = record.unreferencedSinceUs;
  const std::string oldBytes = serde::serialize(legacy);
  ASSERT_OK(casRecord(candidateIds[smallIndex], oldBytes, old->etag));
  auto decoded = deserializeCandidateRecord(oldBytes);
  ASSERT_OK(decoded);
  EXPECT_EQ(decoded->blobLength, 0);
  for (size_t expectedProbes : {1, 0}) {
    ASSERT_OK(runPass());
    EXPECT_EQ(probes, expectedProbes);
    auto updated = readRecord(candidateIds[smallIndex]);
    ASSERT_OK(updated);
    EXPECT_GT(updated->data.size(), oldBytes.size());
    auto current = readCandidate(candidateIds[smallIndex]);
    ASSERT_OK(current);
    EXPECT_EQ(current->record.blobLength, layouts[smallIndex].blobLength);
    EXPECT_EQ(current->record.footerLength, layouts[smallIndex].footerLength);
  }
  TableScanOptions options{.pageSize = 1, .chainConcurrency = 2};
  auto stats = folly::coro::blockingWait(bkvClient_->scanTableStats(table_, bkvConfig_, options, stop_));
  ASSERT_OK(stats);
  EXPECT_EQ(stats->hddBlobs, 12);
  EXPECT_EQ(stats->hddCapacityBytes, capacity);
  EXPECT_EQ(stats->logicalBytes, logical);
  EXPECT_EQ(stats->liveKeys, values.size());
}

TEST_F(BlobKvAdaptiveChunksTest, CompactSmallSourcesThenReclaimAfterGrace) {
  const std::vector<uint8_t> value(1024, 'v');
  ASSERT_OK(put("a", value));
  ASSERT_OK(put("b", value));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  CompactionOptions options;
  auto compact =
      folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, options, stop_, {}, statsDelta_));
  ASSERT_OK(compact);
  EXPECT_EQ(compact->errors, 0);
  EXPECT_EQ(compact->keysMoved, 2);
  EXPECT_EQ(compact->chunksWritten, 1);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCheck));
  auto early = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(early);
  EXPECT_EQ(early->blobsRemoved, 0);

  const auto [begin, end] = candidateChunkRangeForTable(table_);
  size_t aged = 0;
  for (auto chain : keys().chains()) {
    KeyStore::ListOp list{.chainId = chain, .chunkIdBegin = begin, .chunkIdEnd = end, .maxResults = 100};
    ASSERT_OK(folly::coro::blockingWait(keys().listChunks({&list, 1}, {}, Deadline::infinite())));
    ASSERT_TRUE(list.status.isOK());
    for (const auto &meta : list.results) {
      auto candidate = readCandidate(meta.chunkId);
      ASSERT_OK(candidate);
      if (!candidate->record.observationComplete || candidate->record.liveBytes) continue;
      ASSERT_OK(ageCandidate(meta.chunkId));
      ++aged;
    }
  }
  ASSERT_EQ(aged, 2);
  auto reclaimed = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 2);
  TableScanOptions scan;
  auto stats = folly::coro::blockingWait(bkvClient_->scanTableStats(table_, bkvConfig_, scan, stop_));
  ASSERT_OK(stats);
  EXPECT_EQ(stats->hddBlobs, 1);
  EXPECT_EQ(stats->hddCapacityBytes, uint64_t(64_KB));  // The merged tail uses the smallest class, not chunk_size.
  const GetReq requests[] = {{.key = "a"}, {.key = "b"}};
  auto read = folly::coro::blockingWait(bkvClient_->batchGet(table_, requests, false, std::nullopt));
  for (auto &result : read) {
    ASSERT_OK(result);
    ASSERT_TRUE(result->has_value());
    EXPECT_EQ((**result).data, value);
  }
}

TEST_F(BlobKvAdaptiveChunksTest, CompactionOutputFollowsAdaptiveSwitch) {
  const std::vector<uint8_t> value(1024, 'v');
  ASSERT_OK(put("a", value));
  ASSERT_OK(put("b", value));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  bkvClientConfig_.set_adaptive_chunk_size(false);  // Rollback restores fixed-length outputs.
  CompactionOptions options;
  auto compact =
      folly::coro::blockingWait(bkvClient_->compactTable(table_, bkvConfig_, options, stop_, {}, statsDelta_));
  ASSERT_OK(compact);
  EXPECT_EQ(compact->keysMoved, 2);
  EXPECT_EQ(compact->chunksWritten, 1);
  TableScanOptions scan;
  auto stats = folly::coro::blockingWait(bkvClient_->scanTableStats(table_, bkvConfig_, scan, stop_));
  ASSERT_OK(stats);
  EXPECT_EQ(stats->hddBlobs, 3);  // Sources wait for reclaim grace.
  EXPECT_EQ(stats->hddCapacityBytes, 2 * uint64_t(64_KB) + bkvConfig_.chunk_size());
}

}  // namespace hf3fs::testing
