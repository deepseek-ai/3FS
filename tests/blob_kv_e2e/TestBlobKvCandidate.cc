#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/container/F14Map.h>
#include <folly/experimental/Bits.h>
#include <limits>
#include <thread>

#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
using namespace hf3fs::blob_kv;
using namespace hf3fs::blob_kv::maintenance;

class BlobKvCandidateTest : public BlobKvE2EFixture {
 protected:
  // Deletes keys and drops every Pending record, as if the RemoveRef written after the CAS were lost: the Blob
  // loses its references but its bitmap never fills, so only an observation can find it unreferenced.
  void deleteAndLoseRemoveRefs(std::vector<std::string> keys) {
    std::vector<DeleteReq> deletes;
    for (auto &key : keys) deletes.push_back({.key = std::move(key)});
    for (const auto &item : deleteAll(deletes)) ASSERT_OK(item);
    auto pending = scanPending();
    ASSERT_OK(pending);
    for (auto &item : pending->items) ASSERT_OK(removeRecord(item.pendingChunkId));
  }

  // Writes and then deletes each key in its own batch, so every value owns a single-entry Chunk.
  // Returns their Candidate IDs.
  std::vector<ChunkId> writeAndDeleteSingletons(size_t count) {
    const std::vector<uint8_t> value(1024, 'v');
    for (size_t i = 0; i < count; ++i) {
      const auto key = std::to_string(i);
      EXPECT_TRUE(put(key, value));
      EXPECT_TRUE(del(key));
    }
    std::vector<ChunkId> ids;
    auto pending = scanPending();
    EXPECT_TRUE(pending);
    if (!pending) return ids;
    for (const auto &item : pending->items) ids.push_back(candidateId(item.record.chunkUuids.front()));
    EXPECT_EQ(ids.size(), count);
    return ids;
  }

  // Counts KeyRecord reads of the shared Client's KeyStore.
  void countKeyReads(std::atomic<size_t> &reads) {
    keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
      for (const auto &id : ids) {
        if (id.data().front() == KeyStoreChunkType::MetaChunk) ++reads;
      }
    });
  }
};

TEST_F(BlobKvCandidateTest, SharedPackReplayAndDelayedReclaim) {
  const std::vector<uint8_t> value(1024, 'v');
  const PutReq puts[] = {{.key = "a", .data = value.data(), .size = value.size()},
                         {.key = "b", .data = value.data(), .size = value.size()}};
  auto put = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
  ASSERT_OK(put[0]);
  ASSERT_OK(put[1]);
  DeleteReq del{.key = "a"};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted[0]);
  removeClosedAllocations();
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 1);
  const auto &hint = pending->items.front().record;
  ASSERT_EQ(hint.refs.size(), 1);
  const auto id = candidateId(hint.chunkUuids.front());
  auto &store = keys();
  std::atomic<size_t> keyReads{0};
  store.TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    for (const auto &key : ids) {
      if (key.data().front() == KeyStoreChunkType::MetaChunk) ++keyReads;
    }
  });
  auto collected = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(collected);
  EXPECT_EQ(collected->pendingFinished, 1);
  auto first = readRecord(id);
  ASSERT_OK(first);
  ASSERT_TRUE(first->found);
  auto candidate = decodeCandidate(*first);
  ASSERT_OK(candidate);
  EXPECT_EQ(candidate->payloadBytes(), 2 * value.size());
  EXPECT_EQ(candidate->estimatedLiveBytes(), value.size());
  ASSERT_OK(casRecord(makePendingChunkId(table_, Uuid::random()), serde::serialize(hint), {}));
  auto replay = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(replay);
  EXPECT_EQ(replay->updated, 0);
  auto replayed = readRecord(id);
  ASSERT_OK(replayed);
  EXPECT_EQ(replayed->data, first->data);
  EXPECT_EQ(replayed->etag, first->etag);
  PendingRecord allocation = hint;
  allocation.kind = PendingKind::kAllocation;
  allocation.checkMode = PendingCheckMode::kAllKeys;
  allocation.refs.clear();
  allocation.keys.clear();
  ASSERT_OK(casRecord(makePendingChunkId(table_, Uuid::random()), serde::serialize(allocation), {}));
  auto lateAllocation = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(lateAllocation);
  EXPECT_EQ(lateAllocation->updated, 0);
  EXPECT_EQ(lateAllocation->pendingFinished, 1);
  auto afterAllocation = readRecord(id);
  ASSERT_OK(afterAllocation);
  EXPECT_EQ(afterAllocation->etag, replayed->etag);
  EXPECT_EQ(afterAllocation->data, first->data);
  EXPECT_EQ(keyReads.load(), 0);
  store.TEST_setBeforeBatchRead({});
  auto protectedPass = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(protectedPass);
  EXPECT_EQ(protectedPass->blobsRemoved, 0);

  // Retiring the last entry fills the bitmap: the same write records a complete zero observation.
  del.key = "b";
  deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted[0]);
  store.TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    for (const auto &key : ids) {
      if (key.data().front() == KeyStoreChunkType::MetaChunk) ++keyReads;
    }
  });
  auto filled = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(filled);
  EXPECT_EQ(filled->updated, 1);
  auto zero = readRecord(id);
  ASSERT_OK(zero);
  EXPECT_EQ(zero->data.size(), first->data.size());
  candidate = decodeCandidate(*zero);
  ASSERT_OK(candidate);
  EXPECT_TRUE(candidate->fullyRetired());
  EXPECT_TRUE(candidate->observationComplete);
  EXPECT_EQ(candidate->liveBytes, 0);
  ASSERT_NE(candidate->unreferencedSinceUs, 0);
  EXPECT_EQ(candidate->checkedAtUs, candidate->unreferencedSinceUs);
  // Checks leave it alone; reclaim waits for the reader grace.
  auto checked = pass(CandidatePassOptions::Mode::kCheck);
  ASSERT_OK(checked);
  EXPECT_EQ(checked->updated, 0);
  EXPECT_EQ(checked->reclaimBacklog, 1);
  auto young = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(young);
  EXPECT_EQ(young->blobsRemoved, 0);
  EXPECT_EQ(young->reclaimBacklog, 1);
  auto unchanged = readRecord(id);
  ASSERT_OK(unchanged);
  EXPECT_EQ(unchanged->etag, zero->etag);
  candidate->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
  ASSERT_OK(casRecord(id, serde::serialize(*candidate), zero->etag));
  auto reclaimed = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 1);
  EXPECT_EQ(reclaimed->candidatesRemoved, 1);
  EXPECT_EQ(reclaimed->reclaimBacklog, 0);
  EXPECT_EQ(keyReads.load(), 0);  // A full bitmap is evidence; no KeyRecord is read.
  auto gone = readRecord(id);
  ASSERT_OK(gone);
  EXPECT_FALSE(gone->found);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kReclaim));
}

TEST_F(BlobKvCandidateTest, FullBitmapReclaimsWithoutInspection) {
  constexpr size_t kChunks = 2;
  const std::vector<uint8_t> value(1024, 'v');
  for (size_t i = 0; i < kChunks; ++i) {
    PutReq put{.key = std::to_string(i), .data = value.data(), .size = value.size()};
    auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
    ASSERT_OK(written.front());
    DeleteReq del{.key = put.key};
    auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
    ASSERT_OK(deleted.front());
  }
  removeClosedAllocations();
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), kChunks);
  std::vector<ChunkId> ids;
  for (const auto &item : pending->items) {
    ids.push_back(candidateId(item.record.chunkUuids.front()));
  }
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  std::atomic<size_t> footerReads{0}, ownerReads{0};
  chunks.TEST_setBeforeBatchRead([&](auto) { ++footerReads; });
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> reads) {
    for (const auto &read : reads) ownerReads += read.data().front() == KeyStoreChunkType::MetaChunk;
  });
  CandidatePassOptions options{.mode = CandidatePassOptions::Mode::kReclaim,
                               .selection = CandidatePassOptions::Selection::kReadyToReclaim};
  options.scan.pageSize = 1;
  const auto reclaim = [&] {
    return folly::coro::blockingWait(
        runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  };
  // Full, but within the reader grace: nothing is removed.
  auto young = reclaim();
  ASSERT_OK(young);
  EXPECT_EQ(young->blobsRemoved, 0);
  EXPECT_EQ(young->deferred, kChunks);
  EXPECT_EQ(young->reclaimBacklog, kChunks);

  // Past the grace: removal reads neither a Footer nor a KeyRecord. The first Candidate is replaced between the
  // Blob removal and its ETag-conditional removal, so it stays for the next pass.
  for (const auto &id : ids) {
    auto current = readRecord(id);
    ASSERT_OK(current);
    auto record = decodeCandidate(*current);
    ASSERT_OK(record);
    ASSERT_TRUE(record->fullyRetired());
    record->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
    ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));
  }
  std::optional<ChunkId> replaced;
  chunks.TEST_setAfterBatchRemove([&](auto ops) {
    if (replaced) return;
    auto parsed = parseBlobKvBlobId(ops.front().chunkId);
    ASSERT_OK(parsed);
    replaced = makeCandidateChunkId(table_, parsed->uuid);
    auto current = readRecord(*replaced);
    ASSERT_OK(current);
    auto record = decodeCandidate(*current);
    ASSERT_OK(record);
    ASSERT_OK(casRecord(*replaced, serde::serialize(*record), current->etag));
  });
  auto removed = reclaim();
  ASSERT_OK(removed);
  EXPECT_EQ(footerReads, 0);
  EXPECT_EQ(ownerReads, 0);
  EXPECT_EQ(removed->blobsRemoved, kChunks);
  EXPECT_EQ(removed->candidatesRemoved, kChunks - 1);
  EXPECT_EQ(removed->skipped, 1);
  EXPECT_EQ(removed->reclaimBacklog, 1);
  EXPECT_GE(removed->reclaimOldestAgeUs, uint64_t(kCandidateReclaimGrace.asUs().count()));
  chunks.TEST_setAfterBatchRemove({});
  ASSERT_TRUE(replaced);

  // The next pass removes the absent Blob again, which succeeds, and then the Candidate.
  auto replay = reclaim();
  ASSERT_OK(replay);
  EXPECT_EQ(replay->blobsRemoved, 0);
  EXPECT_EQ(replay->missing, 1);
  EXPECT_EQ(replay->candidatesRemoved, 1);
  EXPECT_EQ(replay->reclaimBacklog, 0);
  EXPECT_EQ(footerReads, 0);
  EXPECT_EQ(ownerReads, 0);
  for (const auto &id : ids) {
    auto gone = readRecord(id);
    ASSERT_OK(gone);
    EXPECT_FALSE(gone->found);
  }
}

TEST_F(BlobKvCandidateTest, FullBitmapWithoutObservationStartsGraceWithoutInspection) {
  // A full bitmap written before the zero observation was recorded with it, e.g. by an older maintenance program.
  const std::vector<uint8_t> value(1024, 'v');
  PutReq put{.key = "old", .data = value.data(), .size = value.size()};
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
  ASSERT_OK(written.front());
  DeleteReq del{.key = put.key};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted.front());
  removeClosedAllocations();
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 1);
  const auto id = candidateId(pending->items.front().record.chunkUuids.front());
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  auto current = readRecord(id);
  ASSERT_OK(current);
  auto record = decodeCandidate(*current);
  ASSERT_OK(record);
  ASSERT_TRUE(record->fullyRetired());
  record->observationComplete = false;
  record->checkedAtUs = 0;
  record->unreferencedSinceUs = 0;
  // A saved chain the route disagrees with blocks only deletion; recording the zero observation needs no route.
  record->chainId = flat::ChainId(record->chainId.toUnderType() + 1);
  ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));

  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  std::atomic<size_t> footerReads{0};
  chunks.TEST_setBeforeBatchRead([&](auto) { ++footerReads; });
  using Mode = CandidatePassOptions::Mode;
  using Selection = CandidatePassOptions::Selection;
  CandidatePassOptions options{.mode = Mode::kReclaim, .selection = Selection::kReadyToReclaim};
  const auto run = [&] {
    return folly::coro::blockingWait(
        runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  };
  auto unobserved = run();  // The split reclaim loop leaves it to the observation loop.
  ASSERT_OK(unobserved);
  EXPECT_EQ(unobserved->deferred, 1);
  EXPECT_EQ(unobserved->reclaimBacklog, 1);
  options = {.mode = Mode::kCheck, .selection = Selection::kNeedsObservation};
  auto observed = run();
  ASSERT_OK(observed);
  EXPECT_EQ(observed->updated, 1);
  EXPECT_EQ(observed->blobsRemoved, 0);
  EXPECT_EQ(footerReads, 0);
  current = readRecord(id);
  ASSERT_OK(current);
  record = decodeCandidate(*current);
  ASSERT_OK(record);
  EXPECT_TRUE(record->zeroObserved());
  // The grace starts now: an immediate combined reclaim pass still waits.
  options = {.mode = Mode::kReclaim};
  auto young = run();
  ASSERT_OK(young);
  EXPECT_EQ(young->blobsRemoved, 0);
  EXPECT_EQ(young->deferred, 1);
  EXPECT_EQ(footerReads, 0);
  // A journaled table has no observation loop: its full-bitmap reclaim pass records the zero observation itself.
  record->observationComplete = false;
  record->checkedAtUs = 0;
  record->unreferencedSinceUs = 0;
  ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));
  options = {.mode = Mode::kReclaim, .selection = Selection::kFullyRetired};
  auto journaled = run();
  ASSERT_OK(journaled);
  EXPECT_EQ(journaled->updated, 1);
  EXPECT_EQ(journaled->blobsRemoved, 0);
  EXPECT_EQ(footerReads, 0);
  current = readRecord(id);
  ASSERT_OK(current);
  record = decodeCandidate(*current);
  ASSERT_OK(record);
  EXPECT_TRUE(record->zeroObserved());
}

TEST_F(BlobKvCandidateTest, AllocationAgeAndRegistrationWithoutKeyReads) {
  const std::vector<uint8_t> value(1024, 'a');
  PutReq put{.key = "unpublished", .data = value.data(), .size = value.size()};
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kPublish);
  auto result = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  ASSERT_FALSE(result.front());
  auto &store = keys();
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 1);
  auto &item = pending->items.front();
  CandidatePassOptions options;
  for (bool future : {false, true}) {
    auto current = readRecord(item.pendingChunkId);
    ASSERT_OK(current);
    item.record.createTimestampUs = UtcTime::now().toMicroseconds() + (future ? 60'000'000 : 0);
    ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(item.record), current->etag));
    auto deferred =
        folly::coro::blockingWait(bkvClient_->maintainCandidates(table_, bkvConfig_, options, stop_, {}, statsDelta_));
    ASSERT_OK(deferred);
    EXPECT_EQ(deferred->pendingFinished, 0);
    EXPECT_EQ(deferred->updated, 0);
    // Without a settle age an unclosed Allocation waits for pendingMinAge, in its own class.
    EXPECT_EQ(deferred->pendingBacklog.unclosed.records, 1);
    EXPECT_EQ(deferred->pendingBacklog.young.records + deferred->pendingBacklog.ready.records, 0);
  }
  auto current = readRecord(item.pendingChunkId);
  ASSERT_OK(current);
  item.record.createTimestampUs = UtcTime::now().toMicroseconds() - options.pendingMinAge.asUs().count() - 1;
  ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(item.record), current->etag));
  std::atomic<size_t> keyReads{0};
  store.TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    for (const auto &id : ids) {
      if (id.data().front() == KeyStoreChunkType::MetaChunk) ++keyReads;
    }
  });
  auto collected =
      folly::coro::blockingWait(bkvClient_->maintainCandidates(table_, bkvConfig_, options, stop_, {}, statsDelta_));
  ASSERT_OK(collected);
  EXPECT_EQ(collected->pendingFinished, 1);
  EXPECT_EQ(collected->pendingBacklog.ready.records, 1);
  EXPECT_GE(collected->pendingBacklog.ready.oldestAgeUs, options.pendingMinAge.asUs().count());
  EXPECT_EQ(keyReads.load(), 0);
  auto candidateRead = readRecord(candidateId(item.record.chunkUuids.front()));
  ASSERT_OK(candidateRead);
  ASSERT_TRUE(candidateRead->found);
  auto candidate = decodeCandidate(*candidateRead);
  ASSERT_OK(candidate);
  EXPECT_EQ(candidate->estimatedLiveBytes(), value.size());
  EXPECT_FALSE(candidate->observationComplete);
  EXPECT_EQ(candidate->checkedAtUs, 0);
}

TEST_F(BlobKvCandidateTest, ClosedAllocations) {
  constexpr uint32_t kEntries = 3;
  const std::vector<uint8_t> value(1024, 'c');
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  std::atomic<size_t> footerReads{0};
  chunks.TEST_setBeforeBatchRead([&](auto) { ++footerReads; });
  CandidatePassOptions options;
  options.pendingMinAge = 0_s;
  options.removeUnpublished = true;
  const auto collect = [&] {
    return folly::coro::blockingWait(
        runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  };
  struct Case {
    std::string_view name;
    uint64_t unpublished;  // The outcome's bitmap word.
    bool lengths;          // Write entryLengths.
    uint32_t entryCount;   // entryCounts of the Chunk, which holds kEntries.
    double threshold;
    uint64_t blobsRemoved;
    std::optional<uint64_t> retired;  // The Candidate's bitmap word; nullopt: no Candidate.
    bool kept;                        // Pending kept.
    bool readsFooter;
  };
  const Case cases[] = {
      {"all unpublished", 0b111, false, kEntries, 0.5, 1, std::nullopt, false, false},
      {"partial with lengths", 0b010, true, kEntries, 0.5, 0, 0b010, false, false},
      {"partial from Footer", 0b010, false, kEntries, 0.5, 0, 0b010, false, true},
      {"Footer count mismatch", 0b010, false, kEntries + 1, 0.5, 0, std::nullopt, true, true},
      {"published small", 0, true, kEntries, 0.5, 0, 0, false, false},
      {"published large", 0, true, kEntries, 1e-6, 0, std::nullopt, false, false},
  };
  for (const auto &test : cases) {
    SCOPED_TRACE(test.name);
    // Aborting before publication leaves the Blob and its Allocation; rewrite the Allocation as the case's record.
    std::vector<PutReq> puts;
    const std::string names[kEntries] = {"a", "b", "c"};
    for (const auto &name : names) puts.push_back({.key = name, .data = value.data(), .size = value.size()});
    bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kPublish);
    auto put = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
    bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
    ASSERT_FALSE(put.front());
    auto pending = scanPending();
    ASSERT_OK(pending);
    ASSERT_EQ(pending->items.size(), 1);
    auto item = std::move(pending->items.front());
    auto &record = item.record;
    ASSERT_EQ(record.chunkUuids.size(), 1);
    ASSERT_EQ(record.blobLengths.size(), 1);
    record.createTimestampUs -= 1'000'000;
    record.outcome = AllocationOutcome{};
    record.outcome->entryCounts = {test.entryCount};
    if (test.lengths) record.outcome->entryLengths.assign(test.entryCount, static_cast<uint32_t>(value.size()));
    if (test.unpublished) record.outcome->unpublishedBitmap = {test.unpublished};
    const uint32_t published = test.entryCount - std::popcount(test.unpublished);
    record.outcome->publishedKeys = published;
    record.outcome->publishedBytes = uint64_t(published) * value.size();
    ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(record), item.etag));
    options.compactUtilizationThreshold = test.threshold;
    if (&test == &cases[0]) {
      // Before pendingMinAge a closed Allocation is young and stays.
      options.pendingMinAge = 1_h;
      auto waiting = collect();
      ASSERT_OK(waiting);
      EXPECT_EQ(waiting->pendingFinished, 0);
      EXPECT_EQ(waiting->pendingBacklog.young.records, 1);
      EXPECT_EQ(waiting->pendingBacklog.unclosed.records + waiting->pendingBacklog.ready.records, 0);
      options.pendingMinAge = 0_s;
    }
    footerReads = 0;
    auto result = collect();
    ASSERT_OK(result);
    EXPECT_EQ(result->pendingBacklog.ready.records, 1);
    EXPECT_GE(result->pendingBacklog.ready.oldestAgeUs, 1'000'000);
    EXPECT_EQ(result->blobsRemoved, test.blobsRemoved);
    EXPECT_EQ(result->updated, uint64_t(test.retired.has_value()));
    EXPECT_EQ(result->pendingFinished, uint64_t(!test.kept));
    EXPECT_EQ(result->skipped, uint64_t(test.kept));  // A count mismatch is an error.
    EXPECT_EQ(footerReads > 0, test.readsFooter);
    const auto id = candidateId(record.chunkUuids.front());
    auto candidate = readRecord(id);
    ASSERT_OK(candidate);
    ASSERT_EQ(candidate->found, test.retired.has_value());
    if (test.retired) {
      auto decoded = decodeCandidate(*candidate);
      ASSERT_OK(decoded);
      EXPECT_EQ(decoded->retired, std::vector<uint64_t>{*test.retired});
      EXPECT_EQ(decoded->payloadBytes(), kEntries * value.size());
      EXPECT_EQ(decoded->blobLength, record.blobLengths.front());
    }
    auto retained = readRecord(item.pendingChunkId);
    ASSERT_OK(retained);
    ASSERT_EQ(retained->found, test.kept);
    if (test.kept) {
      KeyStore::RemoveOp remove{.chunkId = item.pendingChunkId, .expectedTag = retained->etag, .result = Status::OK};
      ASSERT_OK(folly::coro::blockingWait(keys().batchRemove(table_, {&remove, 1}, {}, Deadline::infinite())));
      ASSERT_TRUE(remove.result.isOK());
      continue;
    }
    // A replay finds the work done: the Blob already removed, the Candidate and its bits already written.
    ASSERT_OK(casRecord(makePendingChunkId(table_, Uuid::random()), serde::serialize(record), {}));
    auto replay = collect();
    ASSERT_OK(replay);
    EXPECT_EQ(replay->pendingFinished, 1);
    EXPECT_EQ(replay->blobsRemoved, 0);
    EXPECT_EQ(replay->updated, 0);
  }

  // A multipart value: two chunks of one entry each, so the second chunk's entry is entry 1 of the group. Its last
  // part holds one byte, small enough to register, but Compaction never relocates multipart parts.
  const std::vector<uint8_t> large(bkvConfig_.chunkDataCapacity() + 1, 'm');
  options.compactUtilizationThreshold = 0.5;
  for (const uint64_t unpublished : {uint64_t(0), uint64_t(0b11)}) {
    SCOPED_TRACE(unpublished);
    PutReq put{.key = "multipart", .data = large.data(), .size = large.size()};
    bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kPublish);
    auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
    bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
    ASSERT_FALSE(written.front());
    auto pending = scanPending();
    ASSERT_OK(pending);
    ASSERT_EQ(pending->items.size(), 1);
    auto item = std::move(pending->items.front());
    auto &record = item.record;
    ASSERT_EQ(record.chunkUuids.size(), 2);
    record.createTimestampUs -= 1'000'000;
    record.outcome = AllocationOutcome{};
    record.outcome->entryCounts = {1, 1};
    if (unpublished) record.outcome->unpublishedBitmap = {unpublished};
    record.outcome->publishedKeys = unpublished ? 0 : 1;
    record.outcome->publishedBytes = unpublished ? 0 : large.size();
    ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(record), item.etag));
    footerReads = 0;
    if (unpublished) {
      // With deletion off (the service's reclaim switch), a never-published group waits.
      options.removeUnpublished = false;
      auto waiting = collect();
      ASSERT_OK(waiting);
      EXPECT_EQ(waiting->blobsRemoved, 0);
      EXPECT_EQ(waiting->pendingFinished, 0);
      options.removeUnpublished = true;
    }
    auto result = collect();
    ASSERT_OK(result);
    EXPECT_EQ(result->blobsRemoved, unpublished ? 2 : 0);
    EXPECT_EQ(result->updated, 0);
    EXPECT_EQ(result->pendingFinished, 1);
    EXPECT_EQ(footerReads, 0);
    for (const auto &chunk : record.chunkUuids) {
      auto candidate = readRecord(candidateId(chunk));
      ASSERT_OK(candidate);
      EXPECT_FALSE(candidate->found);
    }
  }

  // A commit replaced by another writer before its retry could recognize it closes as unpublished, and the
  // replacement's RemoveRef names the same entry. With both in one page the chunk is still deleted at once.
  PutReq put{.key = "replaced", .data = value.data(), .size = value.size()};
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kPublish);
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  ASSERT_FALSE(written.front());
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 1);
  auto item = std::move(pending->items.front());
  auto record = item.record;
  record.createTimestampUs -= 1'000'000;
  record.outcome = AllocationOutcome{};
  record.outcome->entryCounts = {1};
  record.outcome->unpublishedBitmap = {1};
  ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(record), item.etag));
  PendingRecord removeRef;
  removeRef.kind = PendingKind::kRemoveRef;
  removeRef.checkMode = PendingCheckMode::kHintKeysFirst;
  removeRef.createTimestampUs = record.createTimestampUs;
  removeRef.chunkUuids = record.chunkUuids;
  removeRef.keys = {put.key};
  removeRef.chunkChainTableId = record.chunkChainTableId;
  removeRef.chunkChainTableVersion = record.chunkChainTableVersion;
  removeRef.refs = {{.chunkIndex = Varint32(0), .keyIndex = Varint32(0), .offset = 0, .size = value.size()}};
  HashV1ChainMapper mapper;
  const auto chain = mapper.mapToIndex(table_, item.pendingChunkId, keys().chains().size());
  auto removeRefId = makePendingChunkId(table_, Uuid::random());
  while (mapper.mapToIndex(table_, removeRefId, keys().chains().size()) != chain) {
    removeRefId = makePendingChunkId(table_, Uuid::random());
  }
  ASSERT_OK(casRecord(removeRefId, serde::serialize(removeRef), {}));
  auto result = collect();
  ASSERT_OK(result);
  EXPECT_EQ(result->blobsRemoved, 1);
  EXPECT_EQ(result->updated, 0);
  EXPECT_EQ(result->pendingFinished, 2);
  EXPECT_EQ(result->pendingBacklog.ready.records, 2);  // Every RemoveRef is ready.
  auto candidate = readRecord(candidateId(record.chunkUuids.front()));
  ASSERT_OK(candidate);
  EXPECT_FALSE(candidate->found);

  // An unclosed group waits for its settle age; then its entries no KeyRecord references are retired.
  const std::vector<PutReq> orphans{{.key = "orphan-a", .data = value.data(), .size = value.size()},
                                    {.key = "orphan-b", .data = value.data(), .size = value.size()}};
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kPublish);
  auto orphaned = folly::coro::blockingWait(bkvClient_->batchPut(table_, orphans, true, std::nullopt));
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  ASSERT_FALSE(orphaned.front());
  pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 1);
  const auto orphanChunk = pending->items.front().record.chunkUuids.front();
  options.settleUnclosedAfter = 1_h;
  result = collect();
  ASSERT_OK(result);
  EXPECT_EQ(result->pendingFinished, 0);
  EXPECT_EQ(result->pendingBacklog.unclosed.records, 1);
  EXPECT_EQ(result->pendingBacklog.young.records + result->pendingBacklog.ready.records, 0);
  // A writer whose clock runs two hours behind: the Allocation looks old by its own time, but storage wrote it just
  // now, so it is not settled until it is old by the storage clock too.
  auto lagging = pending->items.front();
  lagging.record.createTimestampUs -= (2_h).asUs().count();
  ASSERT_OK(casRecord(lagging.pendingChunkId, serde::serialize(lagging.record), lagging.etag));
  options.settleUnclosedAfter = 5_s;
  result = collect();
  ASSERT_OK(result);
  EXPECT_EQ(result->pendingFinished, 0);
  std::this_thread::sleep_for(std::chrono::seconds(6));
  result = collect();
  ASSERT_OK(result);
  EXPECT_EQ(result->pendingFinished, 1);
  EXPECT_EQ(result->pendingBacklog.ready.records, 1);
  auto settled = readCandidate(candidateId(orphanChunk));
  ASSERT_OK(settled);
  EXPECT_TRUE(settled->record.fullyRetired());
  EXPECT_TRUE(settled->record.zeroObserved());
}

TEST_F(BlobKvCandidateTest, NewRetirementsKeepObservationsAndDueReclaimRechecks) {
  const std::vector<uint8_t> value(1024, 'v');
  const PutReq puts[] = {{.key = "a", .data = value.data(), .size = value.size()},
                         {.key = "b", .data = value.data(), .size = value.size()},
                         {.key = "c", .data = value.data(), .size = value.size()}};
  const auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
  for (const auto &item : written) ASSERT_OK(item);
  DeleteReq del{.key = "a"};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted.front());
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCheck));

  CandidatePassOptions options{.mode = CandidatePassOptions::Mode::kReclaim};
  std::atomic<size_t> footerReads{0};
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  chunks.TEST_setBeforeBatchRead([&](auto) { ++footerReads; });
  const auto reclaim = [&] {
    return folly::coro::blockingWait(
        runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  };
  auto positive = reclaim();
  ASSERT_OK(positive);
  EXPECT_EQ(positive->deferred, 1);
  EXPECT_EQ(positive->updated, 0);
  EXPECT_EQ(positive->reclaimBacklog, 0);
  EXPECT_EQ(footerReads, 0);

  const auto [begin, end] = candidateChunkRangeForTable(table_);
  std::vector<KeyStore::ListOp> lists;
  for (auto chain : keys().chains())
    lists.push_back({.chainId = chain, .chunkIdBegin = begin, .chunkIdEnd = end, .maxResults = 1});
  ASSERT_OK(folly::coro::blockingWait(keys().listChunks(lists, {}, Deadline::infinite())));
  ChunkId id;
  for (const auto &list : lists) {
    ASSERT_TRUE(list.status.isOK());
    if (!list.results.empty()) id = list.results.front().chunkId;
  }
  auto observed = readRecord(id);
  ASSERT_OK(observed);
  auto before = decodeCandidate(*observed);
  ASSERT_OK(before);
  ASSERT_TRUE(before->observationComplete);
  ASSERT_EQ(before->liveBytes, 2 * value.size());

  // A new retirement that leaves the bitmap short updates only the bitmap: the positive observation stays, so
  // the next check waits for its interval instead of rereading the Blob.
  del.key = "b";
  deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted.front());
  auto retired = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(retired);
  EXPECT_EQ(retired->updated, 1);
  auto current = readRecord(id);
  ASSERT_OK(current);
  auto record = decodeCandidate(*current);
  ASSERT_OK(record);
  EXPECT_EQ(record->estimatedLiveBytes(), value.size());
  EXPECT_TRUE(record->observationComplete);
  EXPECT_EQ(record->liveBytes, before->liveBytes);
  EXPECT_EQ(record->checkedAtUs, before->checkedAtUs);
  auto kept = reclaim();
  ASSERT_OK(kept);
  EXPECT_EQ(kept->deferred, 1);
  EXPECT_EQ(kept->updated, 0);
  EXPECT_EQ(footerReads, 0);

  // Lose c's RemoveRef: the bitmap never fills, so the observation path must find zero references.
  deleteAndLoseRemoveRefs({"c"});
  current = readRecord(id);
  ASSERT_OK(current);
  record = decodeCandidate(*current);
  ASSERT_OK(record);
  ASSERT_FALSE(record->fullyRetired());
  record->checkedAtUs -= options.checkInterval.asUs().count();  // Make the positive observation due.
  ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));
  auto zero = reclaim();
  ASSERT_OK(zero);
  EXPECT_EQ(zero->updated, 1);
  EXPECT_EQ(zero->blobsRemoved, 0);
  EXPECT_GT(footerReads, 0);
  footerReads = 0;
  auto waiting = reclaim();
  ASSERT_OK(waiting);
  EXPECT_EQ(waiting->deferred, 1);
  EXPECT_EQ(waiting->updated, 0);
  EXPECT_EQ(footerReads, 0);

  // Advance only this fixture's observation. A timeout at the final owner read must prevent deletion.
  current = readRecord(id);
  ASSERT_OK(current);
  ASSERT_TRUE(current->found);
  record = decodeCandidate(*current);
  ASSERT_OK(record);
  ASSERT_NE(record->unreferencedSinceUs, 0);
  record->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
  ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));
  options.selection = CandidatePassOptions::Selection::kReadyToReclaim;
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    if (!ids.empty() && ids.front().data().front() == KeyStoreChunkType::MetaChunk)
      keys().TEST_setBatchReadError(Status(StorageClientCode::kTimeout));
  });
  auto failed = reclaim();
  keys().TEST_setBeforeBatchRead({});
  keys().TEST_setBatchReadError(std::nullopt);
  ASSERT_OK(failed);
  EXPECT_EQ(failed->blobsRemoved, 0);
  EXPECT_EQ(failed->skipped, 1);
  EXPECT_GT(footerReads, 0);
  auto after = readRecord(id);
  ASSERT_OK(after);
  ASSERT_TRUE(after->found);
  record = decodeCandidate(*after);
  ASSERT_OK(record);
  EXPECT_FALSE(record->observationComplete);
  EXPECT_EQ(record->unreferencedSinceUs, 0);
  auto deferred = reclaim();
  ASSERT_OK(deferred);
  EXPECT_EQ(deferred->deferred, 1);  // The observation worker must establish zero again after a failed check.
  options.mode = CandidatePassOptions::Mode::kCheck;
  options.selection = CandidatePassOptions::Selection::kNeedsObservation;
  auto retry = reclaim();
  ASSERT_OK(retry);
  EXPECT_EQ(retry->updated, 1);
  EXPECT_EQ(retry->blobsRemoved, 0);  // A fresh zero observation starts a fresh grace.
}

TEST_F(BlobKvCandidateTest, SplitPassFiltersListingsButRereadsBeforeReclaim) {
  using Mode = CandidatePassOptions::Mode;
  using Selection = CandidatePassOptions::Selection;
  const std::vector<uint8_t> value(1024, 'v');
  const PutReq puts[] = {{.key = "source", .data = value.data(), .size = value.size()},
                         {.key = "lost", .data = value.data(), .size = value.size()}};
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
  for (const auto &item : written) ASSERT_OK(item);
  DeleteReq del{.key = "source"};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted.front());
  auto pending = scanPending();
  ASSERT_OK(pending);
  const auto id = candidateId(pending->items.front().record.chunkUuids.front());
  ASSERT_OK(pass(Mode::kCollect));
  deleteAndLoseRemoveRefs({"lost"});  // Unreferenced, but the bitmap never fills: the observation path decides.
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  std::atomic<size_t> footerReads{0}, recordReads{0};
  chunks.TEST_setBeforeBatchRead([&](auto) { ++footerReads; });
  keys().TEST_setBeforeBatchRead([&](auto) { ++recordReads; });
  CandidatePassOptions options{.mode = Mode::kReclaim, .selection = Selection::kReadyToReclaim};
  const auto run = [&] {
    return folly::coro::blockingWait(
        runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  };
  ASSERT_OK(run());  // An unobserved Candidate needs neither an HDD read nor a separate SSD read here.
  EXPECT_EQ(footerReads, 0);
  EXPECT_EQ(recordReads, 0);
  keys().TEST_setAfterListChunks([](auto ops) {
    for (auto &op : ops)
      for (auto &meta : op.results) meta.inlineData.clear();
  });
  ASSERT_OK(run());  // Non-inline values take the normal read/decode path and apply the same selection.
  EXPECT_GT(recordReads, 0);
  EXPECT_EQ(footerReads, 0);
  keys().TEST_setAfterListChunks({});
  options.mode = Mode::kCheck;
  options.selection = Selection::kNeedsObservation;
  auto observed = run();
  ASSERT_OK(observed);
  EXPECT_EQ(observed->updated, 1);
  EXPECT_EQ(observed->blobsRemoved, 0);
  footerReads = 0;
  auto unchanged = run();
  ASSERT_OK(unchanged);
  EXPECT_EQ(unchanged->deferred, 1);
  EXPECT_EQ(footerReads, 0);

  auto current = readRecord(id);
  ASSERT_OK(current);
  auto record = decodeCandidate(*current);
  ASSERT_OK(record);
  record->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
  const std::string mature = serde::serialize(*record);
  keys().TEST_setAfterListChunks([&](auto ops) {
    for (auto &op : ops)
      for (auto &meta : op.results) meta.inlineData.assign(mature);
  });
  options.mode = Mode::kReclaim;
  options.selection = Selection::kReadyToReclaim;
  recordReads = 0;
  auto stale = run();  // Listing claims it is due, but the current record has not finished its grace.
  ASSERT_OK(stale);
  EXPECT_GT(recordReads, 0);
  EXPECT_EQ(stale->deferred, 1);
  EXPECT_EQ(stale->blobsRemoved, 0);
  EXPECT_EQ(footerReads, 0);
  keys().TEST_setAfterListChunks({});
  ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));  // Advance only the test fixture's clock.
  auto reclaimed = run();
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 1);
  EXPECT_GT(footerReads, 0);  // Even a due observation must have a fresh full reference check.
}

TEST_F(BlobKvCandidateTest, ReclaimRequiresZeroReferenceCheckAndReaderGrace) {
  const std::vector<uint8_t> value(1024, 'v');
  const PutReq puts[] = {{.key = "a", .data = value.data(), .size = value.size()},
                         {.key = "b", .data = value.data(), .size = value.size()}};
  auto put = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
  ASSERT_OK(put[0]);
  ASSERT_OK(put[1]);
  DeleteReq del{.key = "a"};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted[0]);
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_FALSE(pending->items.empty());
  const auto id = candidateId(pending->items.front().record.chunkUuids.front());
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  deleteAndLoseRemoveRefs({"b"});  // Without b's bit only a complete zero-reference check can start the grace.
  auto readCandidate = readRecord(id);
  ASSERT_OK(readCandidate);
  ASSERT_TRUE(readCandidate->found);
  auto record = decodeCandidate(*readCandidate);
  ASSERT_OK(record);
  ASSERT_EQ(record->estimatedLiveBytes(), value.size());
  ASSERT_EQ(record->unreferencedSinceUs, 0);
  auto young = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(young);
  EXPECT_EQ(young->blobsRemoved, 0);

  readCandidate = readRecord(id);
  ASSERT_OK(readCandidate);
  record = decodeCandidate(*readCandidate);
  ASSERT_OK(record);
  ASSERT_NE(record->unreferencedSinceUs, 0);
  record->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
  ASSERT_OK(casRecord(id, serde::serialize(*record), readCandidate->etag));
  // New writes to the same keys use fresh chunks and remain readable after old-chunk removal.
  put = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
  ASSERT_OK(put[0]);
  ASSERT_OK(put[1]);
  auto reclaimed = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 1);
  EXPECT_EQ(reclaimed->candidatesRemoved, 1);
  auto replay = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(replay);
  EXPECT_EQ(replay->blobsRemoved, 0);
  const GetReq gets[] = {{.key = "a"}, {.key = "b"}};
  auto values = folly::coro::blockingWait(bkvClient_->batchGet(table_, gets, false, std::nullopt));
  for (auto &item : values) {
    ASSERT_OK(item);
    ASSERT_TRUE(item->has_value());
    EXPECT_EQ((*item)->data, value);
  }
}

TEST_F(BlobKvCandidateTest, MissingAllocationAndCancelledPass) {
  PendingRecord hint;
  hint.chunkUuids = {Uuid::random().asString(), Uuid::random().asString()};
  hint.chunkChainTableId = kHddTableId.toUnderType();
  hint.chunkChainTableVersion = 1;
  const auto id = makePendingChunkId(table_, Uuid::random());
  ASSERT_OK(casRecord(id, serde::serialize(hint), {}));
  stop_.store(true);
  auto cancelled = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_FALSE(cancelled);
  EXPECT_EQ(cancelled.error().code(), StatusCode::kInterrupted);
  stop_.store(false);
  auto &store = keys();
  store.TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    if (!ids.empty() && ids.front().data().starts_with(static_cast<char>(kCandidatePrefix))) stop_.store(true);
  });
  auto interrupted = pass(CandidatePassOptions::Mode::kCollect);
  store.TEST_setBeforeBatchRead({});
  ASSERT_FALSE(interrupted);
  EXPECT_EQ(interrupted.error().code(), StatusCode::kInterrupted);
  stop_.store(false);
  auto result = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(result);
  EXPECT_EQ(result->missing, 2);
  EXPECT_EQ(result->pendingFinished, 1);
  auto gone = readRecord(id);
  ASSERT_OK(gone);
  EXPECT_FALSE(gone->found);
}

TEST_F(BlobKvCandidateTest, ParallelPagesKeepReplacedPending) {
  auto &store = keys();
  HashV1ChainMapper mapper;
  folly::F14FastMap<std::string, ChunkId> pendingIds;
  constexpr size_t kPerChain = 8;
  for (size_t chain = 0; chain < store.chains().size(); ++chain) {
    for (size_t i = 0; i < kPerChain; ++i) {
      auto id = makePendingChunkId(table_, Uuid::random());
      while (mapper.mapToIndex(table_, id, store.chains().size()) != chain) {
        id = makePendingChunkId(table_, Uuid::random());
      }
      auto chunk = Uuid::random();
      PendingRecord hint;
      hint.chunkUuids = {chunk.asString()};
      hint.chunkChainTableId = kHddTableId.toUnderType();
      hint.chunkChainTableVersion = 1;
      ASSERT_OK(casRecord(id, serde::serialize(hint), {}));
      pendingIds.emplace(makeCandidateChunkId(table_, chunk).data(), std::move(id));
    }
  }
  std::atomic<bool> injected{false};
  std::optional<ChunkId> replaced;
  store.TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    if (ids.empty()) return;
    const auto it = pendingIds.find(ids.front().data());
    if (it == pendingIds.end() || injected.exchange(true)) return;
    // Its Pending was already scanned. Replace that revision before the page's batch remove.
    replaced = it->second;
    auto before = readRecord(*replaced);
    ASSERT_OK(before);
    auto hint = deserializePendingRecord({reinterpret_cast<const char *>(before->data.data()), before->data.size()});
    ASSERT_OK(hint);
    ++hint->createTimestampUs;
    ASSERT_OK(casRecord(*replaced, serde::serialize(*hint), before->etag));
  });
  CandidatePassOptions options;
  options.scan.pageSize = 4;
  options.scan.chainConcurrency = 2;
  auto result =
      folly::coro::blockingWait(bkvClient_->maintainCandidates(table_, bkvConfig_, options, stop_, {}, statsDelta_));
  store.TEST_setBeforeBatchRead({});
  ASSERT_OK(result);
  ASSERT_TRUE(replaced);
  EXPECT_EQ(result->scanned, pendingIds.size());
  EXPECT_EQ(result->pendingFinished, pendingIds.size() - 1);
  EXPECT_EQ(result->skipped, 1);
  auto remaining = scanPending();
  ASSERT_OK(remaining);
  ASSERT_EQ(remaining->items.size(), 1);
  EXPECT_EQ(remaining->items.front().pendingChunkId, *replaced);
  EXPECT_EQ(remaining->items.front().record.createTimestampUs, 1);
  auto retried = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(retried);
  EXPECT_EQ(retried->pendingFinished, 1);
}

TEST_F(BlobKvCandidateTest, SlicesIsolateFailedChains) {
  auto &store = keys();
  for (auto mode : {CandidatePassOptions::Mode::kCollect, CandidatePassOptions::Mode::kCheck}) {
    std::vector<ChainScanCursor> cursors(store.chains().size());
    ASSERT_GE(cursors.size(), 2);
    CandidatePassOptions options{.mode = mode};
    options.scan.pagesPerChain = 1;
    options.scan.chainConcurrency = 1;
    store.TEST_setAfterListChunks([&](auto ops) {
      for (auto &op : ops) {
        if (op.chainId == store.chains().front()) op.status = Status(StatusCode::kIOError);
      }
    });
    const auto step = [&] {
      return folly::coro::blockingWait(
          bkvClient_->maintainCandidates(table_, bkvConfig_, options, stop_, cursors, statsDelta_));
    };
    auto first = step();
    ASSERT_OK(first);
    EXPECT_GT(first->skipped, 0);
    EXPECT_FALSE(cursors[0].done);
    EXPECT_FALSE(cursors[0].ready());
    EXPECT_FALSE(cursors[1].done);
    cursors[0].retryAfter = SteadyClock::now() - std::chrono::seconds(1);
    ASSERT_OK(step());
    EXPECT_FALSE(cursors[0].done);
    EXPECT_TRUE(cursors[1].done);
    store.TEST_setAfterListChunks({});
    cursors[0].retryAfter = {};
    ASSERT_OK(step());
    EXPECT_TRUE(cursors[0].done);
  }
}

TEST_F(BlobKvCandidateTest, SizeSelectedStorageCasAndTableCleanup) {
  ChunkCandidateRecord record;
  record.chainId = flat::ChainId(1);
  record.chunkChainTableId = kHddTableId.toUnderType();
  record.chunkChainTableVersion = 1;
  record.capacityBytes = bkvConfig_.chunkDataCapacity();
  for (uint32_t count : {2, 2000}) {
    record.offsets.clear();
    for (uint32_t i = 0; i <= count; ++i) record.offsets.emplace_back(i * 100);
    record.retired.assign(folly::Bits<uint64_t>::blockCount(count), 0);
    const auto bytes = serde::serialize(record).size();
    ASSERT_EQ(bytes <= kInlineValueMaxSize, count == 2);
    const auto id = makeCandidateChunkId(table_, Uuid::random());
    ASSERT_OK(casRecord(id, serde::serialize(record), {}));
    auto original = readRecord(id);
    ASSERT_OK(original);
    ASSERT_OK(record.retire(0, 100));
    ASSERT_OK(casRecord(id, serde::serialize(record), original->etag));
    auto updated = readRecord(id);
    ASSERT_OK(updated);
    EXPECT_EQ(updated->data.size(), bytes);
    EXPECT_EQ(std::string(updated->data.begin(), updated->data.end()), serde::serialize(record));
    EXPECT_FALSE(casRecord(id, serde::serialize(record), original->etag));
  }
  auto &store = keys();
  store.TEST_setAfterListChunks([](std::span<KeyStore::ListOp> ops) {
    for (const auto &op : ops) {
      for (const auto &meta : op.results) {
        EXPECT_EQ(meta.inlineData.empty(), meta.length > kInlineValueMaxSize);
      }
    }
  });
  auto cleanup = cleanupTable(table_);
  ASSERT_OK(cleanup);
  EXPECT_EQ(cleanup->ssdCandidateChunks, 2);
  EXPECT_EQ(cleanup->ssdChunksRemoved, 2);
}

TEST_F(BlobKvCandidateTest, MultipartAndMissingCandidateResidue) {
  const std::vector<uint8_t> value(bkvConfig_.chunkDataCapacity() + 1, 'm');
  PutReq put{.key = "multipart", .data = value.data(), .size = value.size()};
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
  ASSERT_OK(written[0]);
  DeleteReq del{.key = put.key};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted[0]);
  removeClosedAllocations();
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), 1);
  auto &item = pending->items.front();
  auto &hint = item.record;
  ASSERT_EQ(hint.chunkUuids.size(), 2);
  ASSERT_EQ(hint.refs.size(), 2);

  // A fresh mixed hint can retire its explicit range while the legacy member waits.
  std::reverse(hint.refs.begin(), hint.refs.end());
  hint.createTimestampUs = UtcTime::now().toMicroseconds() + 60'000'000;
  PendingRecord partial = hint;
  partial.refs.resize(1);
  ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(partial), item.etag));
  auto collected = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(collected);
  EXPECT_EQ(collected->updated, 1);
  EXPECT_EQ(collected->pendingFinished, 0);
  auto retained = readRecord(item.pendingChunkId);
  ASSERT_OK(retained);
  ASSERT_TRUE(retained->found);

  // Ref order and repeated ranges must not change Chunk assignment or retirement totals.
  hint.refs.push_back(hint.refs.front());
  ASSERT_OK(casRecord(item.pendingChunkId, serde::serialize(hint), retained->etag));
  collected = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(collected);
  EXPECT_EQ(collected->updated, 1);
  EXPECT_EQ(collected->pendingFinished, 1);
  for (const auto &bytes : hint.chunkUuids) {
    auto current = readRecord(candidateId(bytes));
    ASSERT_OK(current);
    ASSERT_TRUE(current->found);
    auto record = decodeCandidate(*current);
    ASSERT_OK(record);
    EXPECT_EQ(record->estimatedLiveBytes(), 0);
    EXPECT_TRUE(record->observationComplete);  // The write that filled the bitmap.
    EXPECT_NE(record->unreferencedSinceUs, 0);
  }
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCheck));
  std::vector<std::pair<ChunkId, ChunkCandidateRecord>> candidates;
  for (const auto &bytes : hint.chunkUuids) {
    auto id = candidateId(bytes);
    auto current = readRecord(id);
    ASSERT_OK(current);
    auto record = decodeCandidate(*current);
    ASSERT_OK(record);
    ASSERT_NE(record->unreferencedSinceUs, 0);
    record->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
    ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));
    candidates.emplace_back(std::move(id), std::move(*record));
  }
  auto reclaimed = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 2);
  // Simulate a lost Candidate deletion after its Blob has already been removed: removing the absent Blob succeeds.
  ASSERT_OK(casRecord(candidates[0].first, serde::serialize(candidates[0].second), {}));
  auto missing = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(missing);
  EXPECT_EQ(missing->missing, 1);
  EXPECT_EQ(missing->blobsRemoved, 0);
  EXPECT_EQ(missing->candidatesRemoved, 1);
}

TEST_F(BlobKvCandidateTest, LegacyHintAndObservationCasConflict) {
  const std::vector<uint8_t> value(1024, 'v');
  PutReq put{.key = "legacy", .data = value.data(), .size = value.size()};
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
  ASSERT_OK(written[0]);
  GetReq get{.key = put.key};
  auto values = folly::coro::blockingWait(bkvClient_->batchGet(table_, {&get, 1}, true, std::nullopt));
  ASSERT_OK(values[0]);
  ASSERT_TRUE(values[0]->has_value());
  const auto &meta = (**values[0]).meta;
  PendingRecord hint;
  hint.kind = PendingKind::kRemoveRef;
  hint.checkMode = PendingCheckMode::kHintKeysFirst;
  hint.keys = {put.key};
  hint.chunkUuids = {meta.locations.front().chunkUuid};
  hint.chunkChainTableId = meta.chunkChainTableId;
  hint.chunkChainTableVersion = meta.chunkChainTableVersion;
  ASSERT_OK(casRecord(makePendingChunkId(table_, Uuid::random()), serde::serialize(hint), {}));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  const auto id = candidateId(hint.chunkUuids.front());
  auto current = readRecord(id);
  ASSERT_OK(current);
  auto candidate = decodeCandidate(*current);
  ASSERT_OK(candidate);
  EXPECT_EQ(candidate->payloadBytes(), value.size());
  EXPECT_TRUE(candidate->observationComplete);  // Legacy RemoveRef always inspects all Footer keys.
  const auto pendingId = makePendingChunkId(table_, Uuid::random());
  ASSERT_OK(casRecord(pendingId, serde::serialize(hint), {}));
  auto &store = keys();
  bool injected = false;
  store.TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
    if (injected || ids.empty() || ids.front().data().front() != KeyStoreChunkType::MetaChunk) return;
    injected = true;
    candidate->checkedAtUs = UtcTime::now().toMicroseconds();
    ASSERT_OK(casRecord(id, serde::serialize(*candidate), current->etag));
  });
  auto checked = pass(CandidatePassOptions::Mode::kCollect);
  ASSERT_OK(checked);
  EXPECT_TRUE(injected);
  EXPECT_EQ(checked->skipped, 1);
  auto after = readRecord(id);
  ASSERT_OK(after);
  EXPECT_EQ(std::string(after->data.begin(), after->data.end()), serde::serialize(*candidate));
  store.TEST_setBeforeBatchRead({});
  auto retained = readRecord(pendingId);
  ASSERT_OK(retained);
  EXPECT_TRUE(retained->found);

  // Retrying a legacy hint retires only its hinted key's unreferenced Footer entries.
  DeleteReq del{.key = put.key};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted.front());
  auto tasks = scanPending();
  ASSERT_OK(tasks);
  for (auto &task : tasks->items) {
    task.record.refs.clear();
    ASSERT_OK(casRecord(task.pendingChunkId, serde::serialize(task.record), task.etag));
  }
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  after = readRecord(id);
  ASSERT_OK(after);
  candidate = decodeCandidate(*after);
  ASSERT_OK(candidate);
  EXPECT_EQ(candidate->estimatedLiveBytes(), 0);
  EXPECT_TRUE(candidate->observationComplete);
}

TEST_F(BlobKvCandidateTest, ReclaimRechecksReferencesAndRejectsInvalidRoutes) {
  constexpr size_t kChunks = 8;
  const std::vector<uint8_t> value(1024, 'v');
  std::vector<ChunkId> ids;
  std::vector<std::string> lost;
  for (size_t i = 0; i < kChunks; ++i) {
    const auto key = std::to_string(i);
    lost.push_back("lost-" + key);
    const PutReq puts[] = {{.key = key, .data = value.data(), .size = value.size()},
                           {.key = lost.back(), .data = value.data(), .size = value.size()}};
    auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, puts, true, std::nullopt));
    for (const auto &item : written) ASSERT_OK(item);
    DeleteReq del{.key = key};
    auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
    ASSERT_OK(deleted[0]);
  }
  removeClosedAllocations();
  auto pending = scanPending();
  ASSERT_OK(pending);
  ASSERT_EQ(pending->items.size(), kChunks);
  for (const auto &item : pending->items) {
    ids.push_back(candidateId(item.record.chunkUuids.front()));
  }
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  deleteAndLoseRemoveRefs(lost);  // Bitmaps stay half full: deletion needs fresh reference checks.
  const auto since = static_cast<uint64_t>(UtcTime::now().toMicroseconds());
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCheck));
  for (size_t i = 0; i < ids.size(); ++i) {
    auto current = readRecord(ids[i]);
    ASSERT_OK(current);
    auto record = decodeCandidate(*current);
    ASSERT_OK(record);
    record->unreferencedSinceUs = since - kCandidateReclaimGrace.asUs().count();
    if (i == 4) {
      record->checkedAtUs = since - 1;
    } else if (i == 5) {
      record->observationComplete = false;  // Retired bitmap alone cannot authorize deletion.
      record->unreferencedSinceUs = 0;
    } else if (i == 6) {
      record->chainId = flat::ChainId(std::numeric_limits<uint32_t>::max());
    } else if (i == 7) {
      record->liveBytes = value.size();
      record->unreferencedSinceUs = 0;
    }
    ASSERT_OK(casRecord(ids[i], serde::serialize(*record), current->etag));
  }
  CandidatePassOptions options{.mode = CandidatePassOptions::Mode::kReclaim};
  options.scan.pageSize = kChunks;
  options.scan.chainConcurrency = kChunks;
  keys().TEST_setBatchReadError(Status(StatusCode::kIOError));
  auto failed =
      folly::coro::blockingWait(bkvClient_->maintainCandidates(table_, bkvConfig_, options, stop_, {}, statsDelta_));
  keys().TEST_setBatchReadError(std::nullopt);
  ASSERT_OK(failed);
  EXPECT_EQ(failed->skipped, kChunks);
  EXPECT_EQ(failed->blobsRemoved, 0);

  std::atomic<uint64_t> ownerReads{0};
  std::atomic<size_t> largestRemoveBatch{0};
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  chunks.TEST_setAfterBatchRemove([&](auto ops) {
    size_t largest = largestRemoveBatch.load();
    while (largest < ops.size() && !largestRemoveBatch.compare_exchange_weak(largest, ops.size())) {
    }
  });
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> reads) {
    for (const auto &id : reads) {
      if (id.data().front() == KeyStoreChunkType::MetaChunk) ++ownerReads;
    }
  });
  auto result = folly::coro::blockingWait(
      runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  keys().TEST_setBeforeBatchRead({});
  ASSERT_OK(result);
  EXPECT_EQ(result->blobsRemoved, 5);
  EXPECT_EQ(result->candidatesRemoved, 5);
  EXPECT_EQ(result->skipped, 1);  // Wrong route must not be used, even for a complete zero observation.
  EXPECT_GE(ownerReads.load(), 5);
  EXPECT_GT(largestRemoveBatch.load(), 1);
  for (size_t i = 0; i < ids.size(); ++i) {
    auto current = readRecord(ids[i]);
    ASSERT_OK(current);
    EXPECT_EQ(current->found, i >= 5);
  }
}

TEST_F(BlobKvCandidateTest, BatchedReclaimKeepsFailedAndReplacedCandidates) {
  std::vector<ChunkId> ids;
  const std::vector<uint8_t> data(1024, 'v');
  for (size_t i = 0; i < 6; ++i) {
    const std::string key = std::to_string(i);
    PutReq put{.key = key, .data = data.data(), .size = data.size()};
    auto written = folly::coro::blockingWait(bkvClient_->batchPut(table_, {&put, 1}, true, std::nullopt));
    ASSERT_OK(written.front());
    DeleteReq del{.key = key};
    auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table_, {&del, 1}, std::nullopt));
    ASSERT_OK(deleted.front());
  }
  removeClosedAllocations();
  auto pending = scanPending();
  ASSERT_OK(pending);
  for (const auto &item : pending->items) {
    ids.push_back(candidateId(item.record.chunkUuids.front()));
  }
  ASSERT_EQ(ids.size(), 6);
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCollect));
  ASSERT_OK(pass(CandidatePassOptions::Mode::kCheck));
  for (const auto &id : ids) {
    auto current = readRecord(id);
    ASSERT_OK(current);
    auto record = decodeCandidate(*current);
    ASSERT_OK(record);
    record->unreferencedSinceUs -= kCandidateReclaimGrace.asUs().count();
    ASSERT_OK(casRecord(id, serde::serialize(*record), current->etag));
  }
  auto started = startChunkStore();
  ASSERT_OK(started);
  auto &chunks = **started;
  ChunkBufAllocator buffers(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  std::atomic<size_t> completions{0};
  chunks.TEST_setAfterBatchRemove([&](auto ops) {
    for (auto &op : ops) {
      const size_t index = completions++;
      if (index == 0) {
        // Simulate an uncertain deletion response: never remove its Candidate.
        op.result = Status(StorageClientCode::kTimeout);
        op.numRemoved = 0;
      } else if (index == 1) {
        auto parsed = parseBlobKvBlobId(op.chunkId);
        ASSERT_OK(parsed);
        auto id = makeCandidateChunkId(table_, parsed->uuid);
        auto current = readRecord(id);
        ASSERT_OK(current);
        auto record = decodeCandidate(*current);
        ASSERT_OK(record);
        ASSERT_OK(
            casRecord(id, serde::serialize(*record), current->etag));  // Replacement must survive the old cleanup CAS.
      }
    }
  });
  CandidatePassOptions options{.mode = CandidatePassOptions::Mode::kReclaim};
  options.scan.pageSize = 16;
  options.scan.chainConcurrency = 8;
  auto reclaimed = folly::coro::blockingWait(
      runCandidatePass(keys(), chunks, buffers, table_, bkvConfig_, options, {}, stop_, {}, statsDelta_));
  chunks.TEST_setAfterBatchRemove({});
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 5);
  EXPECT_EQ(reclaimed->candidatesRemoved, 4);
  EXPECT_EQ(reclaimed->skipped, 2);
  auto retried = pass(CandidatePassOptions::Mode::kReclaim);
  ASSERT_OK(retried);
  EXPECT_EQ(retried->missing, 2);
  EXPECT_EQ(retried->candidatesRemoved, 2);
}

}  // namespace hf3fs::testing
