#include <chrono>
#include <cstring>
#include <map>

#include "client/blob_kv/TableCatalog.h"
#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

using BlobKvStatsTest = BlobKvE2EFixture;
using namespace blob_kv;

TEST_F(BlobKvStatsTest, CountsValuesAndFootprintWithoutChangingData) {
  const auto &table = table_;
  const auto other = Uuid::random();
  const std::vector<uint8_t> small(100, 0x42);
  const std::vector<uint8_t> large(bkvConfig_.chunk_size() + 1, 0x43);
  std::vector<PutReq> requests{
      {.key = "empty", .data = nullptr, .size = 0},
      {.key = "small", .data = small.data(), .size = small.size()},
      {.key = "multipart", .data = large.data(), .size = large.size()},
  };
  for (auto &put : folly::coro::blockingWait(bkvClient_->batchPut(table, requests, true, std::nullopt))) {
    ASSERT_OK(put);
  }
  auto otherPut = folly::coro::blockingWait(bkvClient_->batchPut(other, {&requests[1], 1}, true, std::nullopt));
  ASSERT_OK(otherPut.front());
  DeleteReq deleted{.key = "small"};
  auto removal = folly::coro::blockingWait(bkvClient_->batchDelete(table, {&deleted, 1}, std::nullopt));
  ASSERT_OK(removal.front());

  auto &store = keys();
  // Stats only lists Candidate sizes; even an uninterpreted external value must not require a read.
  const std::string candidateBytes(kInlineValueMaxSize + 1, 'c');
  KeyStore::WriteOp candidate{
      .chunkId = maintenance::makeCandidateChunkId(table, Uuid::random()),
      .data = {reinterpret_cast<const uint8_t *>(candidateBytes.data()), candidateBytes.size()}};
  ASSERT_OK(folly::coro::blockingWait(store.batchWrite(table, {&candidate, 1}, {}, Deadline::infinite())));
  ASSERT_TRUE(candidate.result.isOK());
  store.TEST_setBatchReadError(Status(StatusCode::kIOError));
  const std::atomic<bool> stop{false};
  for (uint32_t concurrency : {1, 2}) {
    TableScanOptions options{.pageSize = 1, .chainConcurrency = concurrency};
    auto stats = folly::coro::blockingWait(bkvClient_->scanTableStats(table, bkvConfig_, options, stop));
    ASSERT_OK(stats);
    EXPECT_EQ(stats->liveKeys, 2);
    EXPECT_EQ(stats->emptyValues, 1);
    EXPECT_EQ(stats->tombstones, 1);
    EXPECT_EQ(stats->logicalBytes, large.size());
    EXPECT_EQ(stats->pendingRecords, 3);  // Two closed Allocations and the delete's RemoveRef.
    EXPECT_GT(stats->pendingBytes, 0);
    EXPECT_GT(stats->metaBytes, 0);
    EXPECT_EQ(stats->hddBlobs, 3);
    EXPECT_EQ(stats->hddCapacityBytes, 3 * bkvConfig_.chunk_size());
    EXPECT_EQ(stats->candidateRecords, 1);
    EXPECT_EQ(stats->candidateBytes, candidateBytes.size());

    auto otherStats = folly::coro::blockingWait(bkvClient_->scanTableStats(other, bkvConfig_, options, stop));
    ASSERT_OK(otherStats);
    EXPECT_EQ(otherStats->liveKeys, 1);
    EXPECT_EQ(otherStats->logicalBytes, small.size());
    EXPECT_EQ(otherStats->pendingRecords, 1);
    EXPECT_EQ(otherStats->candidateRecords, 0);
  }
  // A sample reads every Nth key chain and scales up: with N = the key chain count, only the first key chain is read.
  // HDD is read in full.
  const auto keyChains = store.chains().size();
  HashV1ChainMapper mapper;
  uint64_t onFirstChain = 0;
  for (const auto *key : {"empty", "multipart"}) {
    onFirstChain += mapper.mapToIndex(table, makeMetaChunkId(table, key), keyChains) == 0;
  }
  TableStatsScan sample{.sampleEvery = static_cast<uint32_t>(keyChains)};
  auto sampled = folly::coro::blockingWait(
      bkvClient_->scanTableStats(table, bkvConfig_, TableScanOptions{.pageSize = 1}, stop, sample));
  ASSERT_OK(sampled);
  ASSERT_TRUE(sampled->has_value());
  EXPECT_EQ((**sampled).liveKeys, onFirstChain * keyChains);
  EXPECT_EQ((**sampled).hddBlobs, 3);
  EXPECT_EQ((**sampled).hddCapacityBytes, 3 * bkvConfig_.chunk_size());
  store.TEST_setBatchReadError(std::nullopt);
  std::vector<GetReq> get{{.key = "empty"}, {.key = "small"}, {.key = "multipart"}};
  auto values = folly::coro::blockingWait(bkvClient_->batchGet(table, get, false, std::nullopt));
  for (auto &value : values) ASSERT_OK(value);
  ASSERT_TRUE(values[0]->has_value());
  EXPECT_TRUE((**values[0]).data.empty());
  EXPECT_FALSE(values[1]->has_value());
  ASSERT_TRUE(values[2]->has_value());
  EXPECT_EQ((**values[2]).data, large);
  ASSERT_OK(cleanupTable(other));
}

TEST_F(BlobKvStatsTest, KeyRecordsConvertAcrossInlineThreshold) {
  const auto &table = table_;
  const std::vector<uint8_t> value(100, 0x44);
  const std::map<std::string, std::string> smallTags{{"owner", "alice"}};
  const std::map<std::string, std::string> largeTags{{"big", std::string(2 * kInlineValueMaxSize, 't')}};
  const auto metaId = makeMetaChunkId(table, "key");
  const auto emptyId = makeMetaChunkId(table, "empty");
  auto &store = keys();
  const std::atomic<bool> stop{false};
  // Each overwrite replaces the whole SSD record, so its storage type follows the new size.
  for (const auto *tags : {&smallTags, &largeTags, &smallTags, &largeTags}) {
    const bool external = tags == &largeTags;
    std::vector<PutReq> puts{{.key = "key", .data = value.data(), .size = value.size(), .tags = *tags},
                             {.key = "empty", .data = nullptr, .size = 0, .tags = *tags}};
    for (auto &put : folly::coro::blockingWait(bkvClient_->batchPut(table, puts, true, std::nullopt))) {
      ASSERT_OK(put);
    }
    std::vector<GetReq> gets{{.key = "key"}, {.key = "empty"}};
    auto got = folly::coro::blockingWait(bkvClient_->batchGet(table, gets, false, std::nullopt));
    for (auto &result : got) {
      ASSERT_OK(result);
      ASSERT_TRUE(result->has_value());
      EXPECT_EQ((**result).meta.tags, *tags);
    }
    EXPECT_EQ((**got[0]).data, value);
    EXPECT_TRUE((**got[1]).data.empty());

    size_t listed = 0;
    store.TEST_setAfterListChunks([&](std::span<KeyStore::ListOp> ops) {
      for (const auto &op : ops) {
        for (const auto &meta : op.results) {
          if (meta.chunkId != metaId && meta.chunkId != emptyId) continue;
          ++listed;
          EXPECT_EQ(meta.length > kInlineValueMaxSize, external);
          EXPECT_EQ(meta.inlineData.empty(), external);
        }
      }
    });
    TableScanOptions options{.pageSize = 1, .chainConcurrency = 2};
    auto stats = folly::coro::blockingWait(bkvClient_->scanTableStats(table, bkvConfig_, options, stop));
    store.TEST_setAfterListChunks({});
    ASSERT_OK(stats);
    EXPECT_EQ(listed, 2);
    EXPECT_EQ(stats->liveKeys, 2);
    EXPECT_EQ(stats->tombstones, 0);
    EXPECT_EQ(stats->logicalBytes, value.size());
    EXPECT_EQ(stats->metaBytes > 2 * kInlineValueMaxSize, external);
  }
}

TEST_F(BlobKvStatsTest, StopsAndRejectsIncompleteOrCorruptScans) {
  const auto &table = table_;
  const uint8_t data = 1;
  PutReq put{.key = "key", .data = &data, .size = 1};
  auto written = folly::coro::blockingWait(bkvClient_->batchPut(table, {&put, 1}, true, std::nullopt));
  ASSERT_OK(written.front());
  auto &store = keys();
  std::atomic<bool> stop{true};
  TableScanOptions options{.pageSize = 1, .chainConcurrency = 1};
  const auto scan = [&] {
    return folly::coro::blockingWait(bkvClient_->scanTableStats(table, bkvConfig_, options, stop));
  };
  EXPECT_EQ(scan().error().code(), StatusCode::kInterrupted);
  stop = false;
  options.pageSize = 0;
  EXPECT_EQ(scan().error().code(), StatusCode::kInvalidArg);
  options.pageSize = 1;
  store.TEST_setListChunksError(Status(StatusCode::kIOError));
  EXPECT_EQ(scan().error().code(), StatusCode::kIOError);
  store.TEST_setListChunksError(std::nullopt);
  size_t listed = 0;
  store.TEST_setAfterListChunks([&](auto ops) {
    ++listed;
    ops.front().status = Status(StatusCode::kIOError, "list failure");
  });
  auto failed = scan();
  ASSERT_ERROR(failed, StatusCode::kIOError);
  EXPECT_NE(failed.error().message().find("SSD chain"), std::string::npos);
  EXPECT_EQ(listed, 1);
  EXPECT_FALSE(stop.load());
  store.TEST_setAfterListChunks([&](auto) { stop.store(true); });
  EXPECT_EQ(scan().error().code(), StatusCode::kInterrupted);
  stop = false;
  for (bool beforeBegin : {false, true}) {
    store.TEST_setAfterListChunks([&](auto ops) {
      for (auto &op : ops) {
        for (auto &meta : op.results) meta.chunkId = beforeBegin ? ChunkId{} : op.chunkIdEnd;
      }
    });
    EXPECT_EQ(scan().error().code(), StatusCode::kDataCorruption);
  }
  store.TEST_setAfterListChunks([](auto ops) {
    for (auto &op : ops) {
      if (!op.results.empty()) {
        auto duplicate = op.results.front();
        op.results.push_back(std::move(duplicate));
      }
    }
  });
  EXPECT_EQ(scan().error().code(), StatusCode::kDataCorruption);
  // Listings without a complete inline value fall back to reading the KeyRecord.
  store.TEST_setAfterListChunks([](auto ops) {
    for (auto &op : ops) {
      for (auto &meta : op.results) meta.inlineData.clear();
    }
  });
  auto reread = scan();
  ASSERT_OK(reread);
  EXPECT_EQ(reread->liveKeys, 1);
  EXPECT_EQ(reread->logicalBytes, 1);
  store.TEST_setBatchReadError(Status(StatusCode::kIOError));
  EXPECT_EQ(scan().error().code(), StatusCode::kIOError);
  store.TEST_setBatchReadError(std::nullopt);
  store.TEST_setAfterListChunks({});

  KeyRecord corrupt;
  corrupt.tombstone = true;
  corrupt.crc32 = 1;
  auto encoded = serde::serialize(corrupt);
  KeyStore::WriteOp op{
      .chunkId = makeMetaChunkId(table, put.key),
      .data = {reinterpret_cast<const uint8_t *>(encoded.data()), encoded.size()},
  };
  ASSERT_OK(folly::coro::blockingWait(store.batchWrite(table, {&op, 1}, flat::UserInfo{}, Deadline::infinite())));
  ASSERT_TRUE(op.result) << op.result.describe();
  EXPECT_EQ(scan().error().code(), StatusCode::kDataCorruption);
}

TEST_F(BlobKvStatsTest, SlicesRetainCompletedPagesAndRetryFailedRange) {
  const auto &table = table_;
  auto &store = keys();
  HashV1ChainMapper mapper;
  std::vector<PutReq> puts;
  for (size_t i = 0; puts.size() < 8; ++i) {
    auto key = std::to_string(i);
    if (mapper.mapToIndex(table, makeMetaChunkId(table, key), store.chains().size()) == 0)
      puts.push_back({.key = std::move(key), .data = nullptr, .size = 0});
  }
  for (const auto &result : folly::coro::blockingWait(bkvClient_->batchPut(table, puts, true, std::nullopt)))
    ASSERT_OK(result);
  const std::atomic<bool> stop{false};
  TableScanOptions options{.pageSize = 1, .chainConcurrency = 1, .pagesPerChain = 2};
  TableStatsScan progress;
  size_t pages = 0;
  store.TEST_setAfterListChunks([&](auto ops) {
    if (++pages == 2) ops.front().status = Status(StatusCode::kIOError, "failed second page");
  });
  const auto step = [&] {
    return folly::coro::blockingWait(bkvClient_->scanTableStats(table, bkvConfig_, options, stop, progress));
  };
  auto first = step();
  ASSERT_OK(first);
  EXPECT_FALSE(first->has_value());
  ASSERT_FALSE(progress.ranges.empty());
  auto &failed = progress.ranges.front();
  EXPECT_EQ(failed.stats.liveKeys, 1);
  EXPECT_TRUE(failed.cursor.end);
  EXPECT_FALSE(failed.cursor.ready());
  const auto started = progress.startedAtUs;
  store.TEST_setAfterListChunks({});
  // Simulate a slow round across other tables: even after backoff expires,
  // the failed first range must not take the only slot from healthy ranges.
  failed.cursor.retryAfter = SteadyClock::now() - std::chrono::seconds(1);
  ASSERT_OK(step());
  EXPECT_TRUE(progress.ranges[1].cursor.done);
  EXPECT_EQ(failed.stats.liveKeys, 1);
  failed.cursor.retryAfter = {};
  std::optional<TableStats> snapshot;
  for (size_t i = 0; i < 32 && !snapshot; ++i) {
    auto part = step();
    ASSERT_OK(part);
    snapshot = std::move(*part);
  }
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(snapshot->liveKeys, puts.size());
  EXPECT_EQ(snapshot->hddBlobs, 0);
  EXPECT_EQ(progress.startedAtUs, started);
  EXPECT_TRUE(progress.complete());
  EXPECT_GE(progress.completedAtUs, started);
}

TEST_F(BlobKvStatsTest, JournalFollowsClosuresRemoveRefsAndReclamation) {
  const auto table = Uuid::random();
  const auto unjournaled = Uuid::random();
  auto &store = bkvClient_->keyStore();
  TableCatalog catalog(store);
  const auto deadline = [] { return Deadline::fromTimeout(30'000'000); };
  const auto stored = [&](Uuid id) { return folly::coro::blockingWait(catalog.readStats(id, {}, deadline())); };
  ASSERT_OK(folly::coro::blockingWait(
      catalog.updateStats(table,
                          {.startedAtUs = 1,
                           .completedAtUs = 1,
                           .stats = {},
                           .journal = TableStatsJournal{.startedAtUs = 1, .lastMergedAtUs = 1}},
                          {},
                          deadline())));
  const auto put = [&](Uuid id, const std::string &key, const std::vector<uint8_t> &value) {
    PutReq request{.key = key, .data = value.data(), .size = value.size()};
    return std::move(folly::coro::blockingWait(bkvClient_->batchPut(id, {&request, 1}, true, std::nullopt)).front());
  };
  const std::atomic<bool> stop{false};
  // A pass hands its journal changes back; the service merges them later, here right away.
  const auto maintain = [&](Uuid id, maintenance::CandidatePassOptions options) {
    options.pendingMinAge = 0_s;
    TableStatsDelta delta;
    auto result = folly::coro::blockingWait(bkvClient_->maintainCandidates(id, bkvConfig_, options, stop, {}, delta));
    EXPECT_TRUE(
        folly::coro::blockingWait(catalog.mergeStats(id, TableFeatures::defaultForNewTable(), delta, {}, deadline())));
    return result;
  };
  const maintenance::CandidatePassOptions collect{.mode = maintenance::CandidatePassOptions::Mode::kCollect};

  // Closed Allocations add their published keys, bytes and chunks.
  const std::vector<uint8_t> a(100, 'a'), b(200, 'b');
  ASSERT_OK(put(table, "a", a));
  ASSERT_OK(put(table, "b", b));
  GetReq getA{.key = "a"};
  auto metaA = folly::coro::blockingWait(bkvClient_->batchGet(table, {&getA, 1}, true, std::nullopt));
  ASSERT_OK(metaA.front());
  Uuid chunkA;
  std::memcpy(chunkA.data, (*metaA.front())->meta.locations.front().chunkUuid.data(), sizeof(chunkA.data));
  ASSERT_OK(maintain(table, collect));
  auto counted = stored(table);
  ASSERT_OK(counted);
  EXPECT_EQ(counted->stats.liveKeys, 2);
  EXPECT_EQ(counted->stats.logicalBytes, a.size() + b.size());
  EXPECT_EQ(counted->stats.hddBlobs, 2);
  EXPECT_EQ(counted->stats.hddCapacityBytes, 2 * bkvConfig_.chunk_size());
  ASSERT_TRUE(counted->journal.has_value());
  EXPECT_GT(counted->journal->lastMergedAtUs, 1);

  // A RemoveRef subtracts its key and bytes.
  DeleteReq del{.key = "a"};
  auto deleted = folly::coro::blockingWait(bkvClient_->batchDelete(table, {&del, 1}, std::nullopt));
  ASSERT_OK(deleted.front());
  ASSERT_OK(maintain(table, collect));
  counted = stored(table);
  ASSERT_OK(counted);
  EXPECT_EQ(counted->stats.liveKeys, 1);
  EXPECT_EQ(counted->stats.logicalBytes, b.size());
  EXPECT_EQ(counted->stats.hddBlobs, 2);

  // Reclaiming a's chunk, its bitmap full and past the reader grace, subtracts the Blob.
  const auto candidateId = maintenance::makeCandidateChunkId(table, chunkA);
  auto candidate = folly::coro::blockingWait(store.batchRead(table, {&candidateId, 1}, {}, deadline()));
  ASSERT_OK(candidate);
  auto record = maintenance::deserializeCandidateRecord(
      {reinterpret_cast<const char *>(candidate->front().data.data()), candidate->front().data.size()});
  ASSERT_OK(record);
  ASSERT_TRUE(record->fullyRetired());
  record->unreferencedSinceUs -= maintenance::kCandidateReclaimGrace.asUs().count();
  const auto aged = serde::serialize(*record);
  KeyStore::WriteOp age{.chunkId = candidateId,
                        .data = {reinterpret_cast<const uint8_t *>(aged.data()), aged.size()},
                        .expectedTag = candidate->front().etag};
  ASSERT_OK(folly::coro::blockingWait(store.batchWrite(table, {&age, 1}, {}, deadline())));
  ASSERT_TRUE(age.result.isOK());
  auto reclaimed = maintain(table,
                            {.mode = maintenance::CandidatePassOptions::Mode::kReclaim,
                             .selection = maintenance::CandidatePassOptions::Selection::kReadyToReclaim});
  ASSERT_OK(reclaimed);
  EXPECT_EQ(reclaimed->blobsRemoved, 1);
  counted = stored(table);
  ASSERT_OK(counted);
  EXPECT_EQ(counted->stats.hddBlobs, 1);
  EXPECT_EQ(counted->stats.hddCapacityBytes, bkvConfig_.chunk_size());

  // A scan replaces the counts and keeps the journal.
  auto scanned = folly::coro::blockingWait(
      bkvClient_->scanTableStats(table, bkvConfig_, TableScanOptions{.pageSize = 16, .chainConcurrency = 2}, stop));
  ASSERT_OK(scanned);
  const auto now = UtcTime::now().toMicroseconds();
  ASSERT_OK(folly::coro::blockingWait(
      catalog.updateStats(table,
                          {.startedAtUs = now, .completedAtUs = now, .stats = *scanned, .journal = std::nullopt},
                          {},
                          deadline())));
  counted = stored(table);
  ASSERT_OK(counted);
  EXPECT_EQ(counted->stats.liveKeys, 1);
  EXPECT_EQ(counted->stats.tombstones, 1);
  ASSERT_TRUE(counted->journal.has_value());
  EXPECT_EQ(counted->journal->startedAtUs, 1);

  // A table without a journal is left to scans.
  ASSERT_OK(put(unjournaled, "c", a));
  ASSERT_OK(maintain(unjournaled, collect));
  ASSERT_ERROR(stored(unjournaled), StorageClientCode::kChunkNotFound);

  Client::CleanupOptions cleanup{.execute = true};
  ASSERT_OK(folly::coro::blockingWait(bkvClient_->cleanupTable(table, cleanup)));
  ASSERT_OK(folly::coro::blockingWait(bkvClient_->cleanupTable(unjournaled, cleanup)));
}

}  // namespace
}  // namespace hf3fs::testing
