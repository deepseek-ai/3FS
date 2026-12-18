#include <algorithm>
#include <array>
#include <cstring>
#include <fmt/core.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/GlobalExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <set>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChunkFooter.h"
#include "client/blob_kv/PackEngine.h"
#include "client/blob_kv/PendingMaintenance.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {

using namespace hf3fs::blob_kv;
using namespace hf3fs::blob_kv::maintenance;

// Hand-crafted records, Footers and Blobs on table_. A separate ChunkStore carries the HDD read hooks.
class BlobKvPendingMaintenanceTest : public BlobKvE2EFixture {
 protected:
  static void SetUpTestSuite() {
    BlobKvE2EFixture::SetUpTestSuite();
    if (::testing::Test::HasFatalFailure()) return;
    auto started = startChunkStore();
    ASSERT_OK(started);
    chunkStore_ = std::move(*started);
    bufferAllocator_ =
        std::make_unique<blob_kv::ChunkBufAllocator>(bkvConfig_.chunk_size(), bkvClientConfig_.chunk_buf_total());
  }

  static void TearDownTestSuite() {
    bufferAllocator_.reset();
    chunkStore_.reset();
  }

  void TearDown() override {
    chunkStore_->TEST_setBeforeBatchRead({});
    BlobKvE2EFixture::TearDown();
  }

  struct ReadCounts {
    size_t footers = 0;
    std::map<std::string, size_t> keys;
  };

  void observeReads(ReadCounts &counts) {
    keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) {
      for (const auto &id : ids) {
        if (static_cast<uint8_t>(id.data()[0]) == KeyStoreChunkType::MetaChunk) {
          ++counts.keys[std::string(parseMetaChunkId(id).second)];
        }
      }
    });
    chunkStore_->TEST_setBeforeBatchRead([&](std::span<const ChunkStore::ReadOpBuf> ops) {
      for (const auto &op : ops) {
        if (op.length) ++counts.footers;  // Zero-length metadata probes are not Footer reads.
      }
    });
  }

  void writePending(const ChunkId &id, const PendingRecord &record) {
    ASSERT_OK(writeRecord(id, serde::serialize(record)));
  }

  void writePending(const Uuid &uuid, const PendingRecord &record) {
    writePending(makePendingChunkId(table_, uuid), record);
  }

  void writeRaw(std::string_view key, std::string_view serialized) {
    ASSERT_OK(writeRecord(makeMetaChunkId(table_, key), serialized));
  }

  /// Overwrites a serialized KeyRecord directly in the SSD index.
  void writeMeta(std::string_view key, const KeyRecord &record) { writeRaw(key, serde::serialize(record)); }

  void removeMeta(std::string_view key) { ASSERT_OK(removeRecord(makeMetaChunkId(table_, key))); }

  /// Hint keys do not establish a complete owner directory.
  static PendingRecord makePendingForChunk(const Uuid &uuid) {
    PendingRecord record;
    record.kind = PendingKind::kAllocation;
    record.createTimestampUs = 1;
    record.chunkChainTableId = static_cast<uint32_t>(bkvConfig_.chunk_chain_table_id());
    record.chunkChainTableVersion = static_cast<uint32_t>(bkvConfig_.chunk_chain_table_version());
    record.chunkUuids.emplace_back(uuid.asStringView());
    return record;
  }

  /// A RemoveRef whose hint keys push the record past the inline threshold, so the KeyStore stores it non-inline.
  static PendingRecord makeNonInlinePending(const Uuid &uuid) {
    auto record = makePendingForChunk(uuid);
    record.kind = PendingKind::kRemoveRef;
    for (size_t i = 0; i < 2 * kInlineValueMaxSize / kMaxKeyLen; ++i) record.keys.push_back(fmt::format("{:0128d}", i));
    EXPECT_GT(serde::serialize(record).size(), kInlineValueMaxSize);
    return record;
  }

  ChunkInspectionRequest inspectionRequest(Uuid uuid, std::vector<std::string_view> keys) {
    return {.uuid = uuid,
            .tableId = bkvConfig_.chunk_chain_table_id(),
            .version = bkvConfig_.chunk_chain_table_version(),
            .keys = std::move(keys),
            .checkMode = PendingCheckMode::kAllKeys};
  }

  Result<ChunkInspection> inspect(const ChunkInspectionRequest &request) {
    return folly::coro::blockingWait(
        inspectChunk(keys(), *chunkStore_, *bufferAllocator_, table_, request, bkvConfig_, {}, Deadline::infinite()));
  }

  bool pendingExists(const ChunkId &id) {
    auto readBack = readRecord(id);
    EXPECT_TRUE(readBack.hasValue());
    return readBack.hasValue() && readBack->found;
  }

  void expectUnchanged(const ChunkId &id, const KeyStore::ReadResult &before) {
    auto after = readRecord(id);
    ASSERT_OK(after);
    EXPECT_EQ(after->found, before.found);
    EXPECT_EQ(after->data, before.data);
    EXPECT_EQ(after->etag, before.etag);
  }

  flat::ChainId chainFor(const Uuid &uuid) {
    const auto &chains = chunkStore_->chains();
    return chains[chunkStore_->chainMapper()->mapToIndex(table_, makeBlobId(table_, uuid), chains.size())];
  }

  Result<ReadFooterResult> readFooter(const Uuid &uuid) {
    const auto id = makeBlobId(table_, uuid);
    const auto chain = chainFor(uuid);
    auto result = folly::coro::blockingWait(batchReadFooters(*chunkStore_,
                                                             *bufferAllocator_,
                                                             table_,
                                                             {&id, 1},
                                                             {&chain, 1},
                                                             {},
                                                             bkvConfig_.chunk_size(),
                                                             bkvConfig_.footer_reserved(),
                                                             {},
                                                             Deadline::infinite()));
    RETURN_ON_ERROR(result);
    if (result->size() != 1) return makeError(StatusCode::kUnknown, "unexpected footer read count");
    return std::move((*result)[0]);
  }

  void expectBlobExists(const Uuid &uuid, bool exists) {
    auto footer = readFooter(uuid);
    ASSERT_OK(footer);
    EXPECT_EQ(footer->exists, exists);
    if (!exists) EXPECT_TRUE(footer->status.isOK()) << footer->status.describe();
  }

  void removeBlob(const Uuid &uuid) {
    ChunkStore::RemoveOp op{.chunkId = makeBlobId(table_, uuid), .chainId = chainFor(uuid)};
    ASSERT_OK(folly::coro::blockingWait(chunkStore_->batchRemove(table_, {&op, 1}, {}, Deadline::infinite())));
    ASSERT_TRUE(op.result.isOK()) << op.result.describe();
    ASSERT_EQ(op.numRemoved, 1u);
  }

  // Writes a full-size Blob holding only `footer`, or garbage when `footer` is absent.
  void writeFooterBlob(const Uuid &uuid, const std::optional<ChunkFooter> &footer) {
    auto buffer = bufferAllocator_->tryAlloc();
    ASSERT_TRUE(buffer.has_value());
    std::memset(buffer->ptr(), 0, bkvConfig_.chunk_size());
    if (footer) {
      const auto footerSize = footer->wireSize();
      ASSERT_LE(footerSize, bkvConfig_.footer_reserved());
      ASSERT_OK(footer->serializeInto(buffer->ptr() + bkvConfig_.chunk_size() - footerSize, footerSize));
    }
    ChunkStore::WriteOp op{.chunkUuid = uuid,
                           .buf = *buffer,
                           .dataLen = static_cast<uint32_t>(bkvConfig_.chunk_size()),
                           .chunkSize = static_cast<uint32_t>(bkvConfig_.chunk_size()),
                           .result = Status::OK};
    ASSERT_OK(folly::coro::blockingWait(chunkStore_->batchWrite(table_, {&op, 1}, {}, Deadline::infinite())));
    ASSERT_TRUE(op.result.isOK()) << op.result.describe();
  }

  static KeyRecord referenceTo(const Uuid &uuid, uint64_t offset, uint64_t size) {
    KeyRecord record;
    record.chunkChainTableId = static_cast<uint32_t>(bkvConfig_.chunk_chain_table_id());
    record.chunkChainTableVersion = static_cast<uint32_t>(bkvConfig_.chunk_chain_table_version());
    record.createTimestampUs = 1;
    Location location;
    location.chunkUuid = std::string(uuid.asStringView());
    location.offset = offset;
    location.size = size;
    record.locations.push_back(std::move(location));
    return record;
  }

  /// Helper: extract the chunk Uuid from a key's first location.
  Uuid chunkUuidOf(const std::string &key) {
    auto getResult = getMeta(key);
    EXPECT_TRUE(getResult.hasValue() && getResult->has_value());
    auto uuidRes = uuidFromLocation((*getResult)->meta.locations[0]);
    EXPECT_TRUE(uuidRes.hasValue());
    return *uuidRes;
  }

  std::optional<PendingItem> findPendingByFooterKey(std::string_view key) {
    auto scan = scanPending();
    if (scan.hasError()) return std::nullopt;
    for (auto &item : scan->items) {
      if (item.record.kind != PendingKind::kAllocation) continue;
      for (const auto &rawUuid : item.record.chunkUuids) {
        auto footer = readFooter(toUuid(rawUuid));
        if (footer.hasError() || !footer->exists || !footer->status.isOK()) continue;
        for (const auto &entry : footer->footer.entries) {
          if (entry.key == key) return std::move(item);
        }
      }
    }
    return std::nullopt;
  }

  static std::unique_ptr<blob_kv::ChunkStore, Stop> chunkStore_;
  static std::unique_ptr<blob_kv::ChunkBufAllocator> bufferAllocator_;
};

inline std::unique_ptr<blob_kv::ChunkStore, BlobKvE2EFixture::Stop> BlobKvPendingMaintenanceTest::chunkStore_;
inline std::unique_ptr<blob_kv::ChunkBufAllocator> BlobKvPendingMaintenanceTest::bufferAllocator_;

TEST_F(BlobKvPendingMaintenanceTest, ScanAllPending_CollectsEveryPage) {
  auto empty = scanPending();
  ASSERT_OK(empty);
  EXPECT_EQ(empty->numDiscovered, 0u);
  EXPECT_TRUE(empty->items.empty());
  constexpr size_t kNumRecords = 7;  // Two chains: at least one chain needs more than one page of two.
  std::set<ChunkId> written;
  for (size_t i = 0; i < kNumRecords; ++i) {
    const auto uuid = Uuid::random();
    writePending(uuid, makePendingForChunk(Uuid::random()));
    written.insert(makePendingChunkId(table_, uuid));
  }
  auto scanResult = folly::coro::blockingWait(scanAllPending(keys(), table_, 2, {}, Deadline::infinite()));
  ASSERT_OK(scanResult);
  std::set<ChunkId> found;
  for (const auto &item : scanResult->items) EXPECT_TRUE(found.insert(item.pendingChunkId).second);
  EXPECT_EQ(found, written);
}

TEST_F(BlobKvPendingMaintenanceTest, PendingScanDecodesInlineBodiesAndReadsTheRest) {
  // Two inline records and one non-inline record, all on one page per chain.
  std::map<ChunkId, PendingRecord> written;
  for (size_t i = 0; i < 2; ++i) {
    const auto id = makePendingChunkId(table_, Uuid::random());
    written[id] = makePendingForChunk(Uuid::random());
    writePending(id, written[id]);
  }
  const auto nonInline = makePendingChunkId(table_, Uuid::random());
  written[nonInline] = makeNonInlinePending(Uuid::random());
  writePending(nonInline, written[nonInline]);

  std::vector<ChunkId> readBack;
  keys().TEST_setBeforeBatchRead(
      [&](std::span<const ChunkId> ids) { readBack.insert(readBack.end(), ids.begin(), ids.end()); });
  auto scan = scanPending();
  keys().TEST_setBeforeBatchRead({});
  ASSERT_OK(scan);
  // Only the non-inline record is read back.
  EXPECT_EQ(readBack, std::vector<ChunkId>{nonInline});
  EXPECT_EQ(scan->numDiscovered, 3u);
  EXPECT_EQ(scan->numInvalid, 0u);
  EXPECT_EQ(scan->numReadFailed, 0u);
  ASSERT_EQ(scan->items.size(), 3u);
  for (const auto &item : scan->items) {
    SCOPED_TRACE(fmt::format("{}", item.pendingChunkId));
    ASSERT_TRUE(written.contains(item.pendingChunkId));
    EXPECT_EQ(serde::serialize(item.record), serde::serialize(written[item.pendingChunkId]));
    // Inline or not, the ETag is the current revision's, as a read would return.
    auto raw = readRecord(item.pendingChunkId);
    ASSERT_OK(raw);
    EXPECT_EQ(item.etag, raw->etag);
    EXPECT_FALSE(item.etag.empty());
  }
}

TEST_F(BlobKvPendingMaintenanceTest, PendingScanReadsInlineBodiesThatDisagreeWithTheListing) {
  const auto id = makePendingChunkId(table_, Uuid::random());
  const auto record = makePendingForChunk(Uuid::random());
  writePending(id, record);
  // A listing whose inline body is truncated or missing falls back to a read.
  for (const bool truncate : {true, false}) {
    SCOPED_TRACE(truncate);
    keys().TEST_setAfterListChunks([&](std::span<KeyStore::ListOp> ops) {
      for (auto &op : ops) {
        for (auto &meta : op.results) {
          meta.inlineData =
              truncate ? storage::InlineData(std::string_view(meta.inlineData).substr(1)) : storage::InlineData{};
        }
      }
    });
    std::vector<ChunkId> readBack;
    keys().TEST_setBeforeBatchRead(
        [&](std::span<const ChunkId> ids) { readBack.insert(readBack.end(), ids.begin(), ids.end()); });
    auto scan = scanPending();
    keys().TEST_setBeforeBatchRead({});
    keys().TEST_setAfterListChunks({});
    ASSERT_OK(scan);
    EXPECT_EQ(readBack, std::vector<ChunkId>{id});
    ASSERT_EQ(scan->items.size(), 1u);
    EXPECT_EQ(serde::serialize(scan->items[0].record), serde::serialize(record));
    EXPECT_EQ(scan->numInvalid, 0u);
  }
}

TEST_F(BlobKvPendingMaintenanceTest, PendingScanRejectsMalformedInlineBodiesWithoutReading) {
  auto invalid = makePendingForChunk(Uuid::random());
  invalid.checkMode = PendingCheckMode::kHintKeysFirst;  // Without keys: fails validatePendingRecord.
  writePending(Uuid::random(), invalid);
  size_t reads = 0;
  keys().TEST_setBeforeBatchRead([&](std::span<const ChunkId> ids) { reads += ids.size(); });
  auto scan = scanPending();
  keys().TEST_setBeforeBatchRead({});
  ASSERT_OK(scan);
  EXPECT_EQ(reads, 0u);
  EXPECT_EQ(scan->numDiscovered, 1u);
  EXPECT_EQ(scan->numInvalid, 1u);
  EXPECT_TRUE(scan->items.empty());
}

TEST_F(BlobKvPendingMaintenanceTest, ScanAllPending_PropagatesFailures) {
  // Inline records are decoded from the listing; only a non-inline record is read back.
  Uuid uuid = Uuid::random();
  writePending(uuid, makeNonInlinePending(Uuid::random()));

  keys().TEST_setListChunksError(Status(StorageClientCode::kTimeout));
  ASSERT_ERROR(scanPending(), StorageClientCode::kTimeout);
  keys().TEST_setListChunksError(std::nullopt);

  keys().TEST_setBatchReadError(Status(StorageClientCode::kTimeout));
  auto scanResult = scanPending();
  keys().TEST_setBatchReadError(std::nullopt);
  ASSERT_OK(scanResult);
  EXPECT_GT(scanResult->numDiscovered, 0u);
  EXPECT_EQ(scanResult->numReadFailed, scanResult->numDiscovered);
  EXPECT_TRUE(scanResult->items.empty());
  EXPECT_TRUE(pendingExists(makePendingChunkId(table_, uuid)));
}

TEST_F(BlobKvPendingMaintenanceTest, BatchReadFooters_RejectsInvalidArguments) {
  auto result = folly::coro::blockingWait(batchReadFooters(*chunkStore_,
                                                           *bufferAllocator_,
                                                           table_,
                                                           std::span<const ChunkId>{},
                                                           std::span<const flat::ChainId>{},
                                                           {},
                                                           /*chunkSize=*/1024,
                                                           /*footerReserved=*/1024,
                                                           {},
                                                           Deadline::infinite()));
  ASSERT_ERROR(result, StatusCode::kFoundBug);

  result = folly::coro::blockingWait(batchReadFooters(*chunkStore_,
                                                      *bufferAllocator_,
                                                      Uuid::zero(),
                                                      std::span<const ChunkId>{},
                                                      std::span<const flat::ChainId>{},
                                                      {},
                                                      static_cast<uint32_t>(bkvConfig_.chunk_size()),
                                                      static_cast<uint32_t>(bkvConfig_.footer_reserved()),
                                                      {},
                                                      Deadline::infinite()));
  ASSERT_ERROR(result, StatusCode::kInvalidArg);

  ChunkBufAllocator emptyAllocator(bkvConfig_.chunk_size(), 0);
  result = folly::coro::blockingWait(batchReadFooters(*chunkStore_,
                                                      emptyAllocator,
                                                      table_,
                                                      std::span<const ChunkId>{},
                                                      std::span<const flat::ChainId>{},
                                                      {},
                                                      static_cast<uint32_t>(bkvConfig_.chunk_size()),
                                                      static_cast<uint32_t>(bkvConfig_.footer_reserved()),
                                                      {},
                                                      Deadline::infinite()));
  ASSERT_ERROR(result, StatusCode::kInvalidArg);

  ChunkId chunkId = makeBlobId(table_, Uuid::random());
  result = folly::coro::blockingWait(batchReadFooters(*chunkStore_,
                                                      *bufferAllocator_,
                                                      table_,
                                                      {&chunkId, 1},
                                                      std::span<const flat::ChainId>{},
                                                      {},
                                                      /*chunkSize=*/1024,
                                                      /*footerReserved=*/128,
                                                      {},
                                                      Deadline::infinite()));
  ASSERT_ERROR(result, StatusCode::kFoundBug);
}

TEST_F(BlobKvPendingMaintenanceTest, BlobLevelListUsesExactTableRange) {
  const auto otherTable = Uuid::random();
  std::vector<uint8_t> targetData(1024, 0x61);
  std::vector<uint8_t> otherData(1024, 0x62);
  ASSERT_OK(put("range-target", targetData));
  PutReq otherPut{.key = "range-other", .data = otherData.data(), .size = otherData.size()};
  auto otherWritten = folly::coro::blockingWait(bkvClient_->batchPut(otherTable, {&otherPut, 1}, true, std::nullopt));
  ASSERT_OK(otherWritten.front());
  const auto expectedBlobId = makeBlobId(table_, chunkUuidOf("range-target"));

  auto &mgmtdClient = *fsClient_->mgmtd_client();
  storage::client::blob::StorageClientBlobImpl blobClient(hf3fs::ClientId::random(), chunkStoreCfg_, mgmtdClient);
  ASSERT_OK(blobClient.start(folly::getGlobalCPUExecutor()));
  SCOPE_EXIT { blobClient.stop(); };
  auto [begin, end] = blobIdRangeForTable(table_);
  size_t foundExpected = 0;
  for (auto chain : chunkStore_->chains()) {
    auto list = blobClient.createListChunksOp(chain, begin, end, 1000);
    ASSERT_OK(folly::coro::blockingWait(blobClient.listChunks({&list, 1}, {})));
    ASSERT_TRUE(list.status()) << list.status().describe();
    for (const auto &meta : list.result.chunkMetaVec) {
      auto parsed = parseBlobKvBlobId(meta.chunkId);
      ASSERT_TRUE(parsed.hasValue()) << parsed.error().describe();
      EXPECT_EQ(parsed->table, table_);
      foundExpected += meta.chunkId == expectedBlobId;
    }
  }
  EXPECT_EQ(foundExpected, 1u);
  ASSERT_OK(cleanupTable(otherTable));
}

TEST_F(BlobKvPendingMaintenanceTest, ForegroundLWWClosureRecordsPublication) {
  for (bool tombstone : {false, true}) {
    const auto key = "maintenance-lww-loser-" + std::to_string(tombstone);
    std::vector<uint8_t> originalData(128, 0x31);
    ASSERT_OK(put(key, originalData));
    auto pendingAfterPut = scanPending();
    ASSERT_OK(pendingAfterPut);
    ASSERT_EQ(pendingAfterPut->items.size(), 1u);
    const auto &published = pendingAfterPut->items.front().record.outcome;
    ASSERT_TRUE(published.has_value()) << "A decided write group is closed";
    EXPECT_TRUE(published->unpublishedBitmap.empty());
    EXPECT_EQ(uint32_t(published->publishedKeys), 1u);
    EXPECT_EQ(uint64_t(published->publishedBytes), originalData.size());
    removeClosedAllocations();
    auto original = getMeta(key);
    ASSERT_OK(original);
    ASSERT_TRUE(original->has_value());
    auto winner = tombstone ? KeyRecord{} : (*original)->meta;
    winner.tombstone = tombstone;
    winner.createTimestampUs = UtcTime::now().toMicroseconds() + 3'600'000'000ULL;
    writeMeta(key, winner);
    const auto keyId = makeMetaChunkId(table_, key);
    auto before = readRecord(keyId);
    ASSERT_OK(before);

    auto lost = put(key, std::vector<uint8_t>(256, 0x32));
    if (tombstone) {
      ASSERT_ERROR(lost, StorageClientCode::kStaleVersion);
    } else {
      ASSERT_OK(lost);
    }
    auto pending = findPendingByFooterKey(key);
    ASSERT_TRUE(pending.has_value()) << "Unpublished data must retain its Allocation Pending";
    ASSERT_EQ(pending->record.chunkUuids.size(), 1u);
    // Losing LWW is a definite result: the group is closed with its entry unpublished.
    ASSERT_TRUE(pending->record.outcome.has_value());
    EXPECT_EQ(pending->record.outcome->unpublishedBitmap, std::vector<uint64_t>{1});
    EXPECT_EQ(uint32_t(pending->record.outcome->publishedKeys), 0u);
    const auto uuid = toUuid(pending->record.chunkUuids[0]);

    auto inspected = inspect(inspectionRequest(uuid, {}));
    ASSERT_OK(inspected);
    EXPECT_EQ(inspected->references.state, ReferenceState::kUnreferenced);
    EXPECT_EQ(inspected->references.liveBytes, 0u);
    EXPECT_TRUE(pendingExists(pending->pendingChunkId));
    expectUnchanged(keyId, *before);

    expectBlobExists(uuid, true);
    ASSERT_OK(removeRecord(pending->pendingChunkId));
    removeBlob(uuid);
    auto after = get(key);
    ASSERT_OK(after);
    EXPECT_EQ(after->has_value(), !tombstone);
    if (!tombstone) {
      ASSERT_TRUE(after->has_value());
      EXPECT_EQ((*after)->data, originalData);
    }
  }

  // An uncertain publication leaves the group unclosed: here the KeyRecord write commits but reports a timeout.
  const std::string key = "maintenance-lww-uncertain";
  const auto keyId = makeMetaChunkId(table_, key);
  keys().TEST_setAfterStorageWrite([&](std::span<storage::client::UpdateOp> writes) {
    for (auto &write : writes) {
      if (write.chunkId == keyId && write.success()) write.result.lengthInfo = makeError(StorageClientCode::kTimeout);
    }
  });
  ASSERT_ERROR(put(key, std::vector<uint8_t>(64, 0x33)), StorageClientCode::kTimeout);
  keys().TEST_setAfterStorageWrite({});
  auto pending = findPendingByFooterKey(key);
  ASSERT_TRUE(pending.has_value());
  EXPECT_FALSE(pending->record.outcome.has_value());
  auto committed = get(key);
  ASSERT_OK(committed);
  EXPECT_TRUE(committed->has_value());
  // Settled past its age, the group keeps its committed entry: only entries no KeyRecord references are retired.
  CandidatePassOptions settle{.mode = CandidatePassOptions::Mode::kCollect};
  settle.pendingMinAge = 0_s;
  settle.settleUnclosedAfter = 0_s;
  auto settled =
      folly::coro::blockingWait(bkvClient_->maintainCandidates(table_, bkvConfig_, settle, stop_, {}, statsDelta_));
  ASSERT_OK(settled);
  EXPECT_EQ(settled->pendingFinished, 1);
  auto candidate = readCandidate(candidateId(pending->record.chunkUuids.front()));
  ASSERT_OK(candidate);
  EXPECT_EQ(candidate->record.retired, std::vector<uint64_t>{0});
  EXPECT_EQ(candidate->record.liveBytes, 64);
}

TEST_F(BlobKvPendingMaintenanceTest, ExtendedKeyRecordRemainsReadableAndProtectsBlob) {
  const std::string key = "extended-owner-metadata";
  const std::vector<uint8_t> data(256, 0xE6);
  ASSERT_OK(put(key, data));
  auto original = getMeta(key);
  ASSERT_TRUE(original.hasValue() && original->has_value());
  const auto uuid = chunkUuidOf(key);

  const auto bytes = serde::serialize((*original)->meta);
  serde::In<std::string_view> input(bytes);
  auto body = input.parseTable();
  ASSERT_OK(body);
  serde::Out<DownwardBytes<net::Allocator<>>> output;
  const auto start = output.tableBegin(false);
  serde::serialize(std::string("future-field"), output);
  output.append(body->str().data(), body->str().size());
  output.tableEnd(start);
  writeRaw(key, output.bytes().toString());
  auto before = readRecord(makeMetaChunkId(table_, key));
  ASSERT_OK(before);
  ASSERT_TRUE(before->found);

  for (const bool metaOnly : {false, true}) {
    auto read = metaOnly ? getMeta(key) : get(key);
    ASSERT_TRUE(read.hasValue() && read->has_value());
    EXPECT_EQ(serde::serialize((*read)->meta), bytes);
    if (!metaOnly) EXPECT_EQ((*read)->data, data);
  }
  auto inspected = inspect(inspectionRequest(uuid, {}));
  ASSERT_OK(inspected);
  EXPECT_EQ(inspected->references.state, ReferenceState::kReferenced);
  EXPECT_EQ(inspected->references.liveBytes, data.size());
  EXPECT_TRUE(inspected->status.isOK());
  expectBlobExists(uuid, true);
  expectUnchanged(makeMetaChunkId(table_, key), *before);
}

TEST_F(BlobKvPendingMaintenanceTest, PendingPagesReturnReadETags) {
  const Uuid first = Uuid::random();
  const Uuid second = Uuid::random();
  writePending(first, makePendingForChunk(Uuid::random()));
  writePending(second, makePendingForChunk(Uuid::random()));
  PendingScanCursor cursor;
  std::vector<PendingItem> items;
  size_t pages = 0;
  while (true) {
    auto page = folly::coro::blockingWait(scanPendingPage(keys(), table_, cursor, 1, {}, Deadline::infinite()));
    ASSERT_OK(page);
    ASSERT_LE(page->records.numDiscovered, 1u);
    EXPECT_EQ(page->records.numInvalid, 0u);
    for (auto &item : page->records.items) {
      auto raw = readRecord(item.pendingChunkId);
      ASSERT_OK(raw);
      EXPECT_EQ(item.etag, raw->etag);
      EXPECT_FALSE(item.etag.empty());
      items.push_back(std::move(item));
    }
    ++pages;
    if (page->done) break;
    cursor = page->next;
  }
  ASSERT_EQ(items.size(), 2u);
  EXPECT_GE(pages, 2u);
  EXPECT_NE(items[0].pendingChunkId, items[1].pendingChunkId);
}

TEST_F(BlobKvPendingMaintenanceTest, PendingPageFailureDoesNotConsumeCursorAndRejectsMalformedRecords) {
  PendingScanCursor cursor;
  keys().TEST_setListChunksError(Status(StorageClientCode::kTimeout));
  auto failed = folly::coro::blockingWait(scanPendingPage(keys(), table_, cursor, 1, {}, Deadline::infinite()));
  keys().TEST_setListChunksError(std::nullopt);
  ASSERT_ERROR(failed, StorageClientCode::kTimeout);
  EXPECT_EQ(cursor.chainIndex, 0u);
  EXPECT_FALSE(cursor.end.has_value());

  auto invalid = makePendingForChunk(Uuid::random());
  invalid.checkMode = PendingCheckMode::kHintKeysFirst;
  const auto id = Uuid::random();
  writePending(id, invalid);
  auto scan = scanPending();
  ASSERT_OK(scan);
  EXPECT_EQ(scan->numInvalid, 1u);
  EXPECT_TRUE(scan->items.empty());
  EXPECT_TRUE(pendingExists(makePendingChunkId(table_, id)));

  auto badSize = folly::coro::blockingWait(scanPendingPage(keys(), table_, cursor, 0, {}, Deadline::infinite()));
  ASSERT_ERROR(badSize, StatusCode::kInvalidArg);
  cursor.end = makePendingChunkId(Uuid::random(), Uuid::random());
  auto badRange = folly::coro::blockingWait(scanPendingPage(keys(), table_, cursor, 1, {}, Deadline::infinite()));
  ASSERT_ERROR(badRange, StatusCode::kInvalidArg);
}

TEST_F(BlobKvPendingMaintenanceTest, ForegroundAllocationOmitsKeysAndStaysInline) {
  const uint8_t value = 42;
  std::vector<PutReq> requests;
  for (size_t i = 0; i < 40; ++i) {
    auto key = fmt::format("{:0128d}", i);
    requests.push_back({.key = std::move(key), .data = &value, .size = 1});
  }
  bkvClient_->TEST_setAbortBeforeStep(BlobKvStepType::kHddWrite);
  auto writes = putAll(requests);
  bkvClient_->TEST_setAbortBeforeStep(std::nullopt);
  ASSERT_EQ(writes.size(), requests.size());
  for (const auto &write : writes) EXPECT_TRUE(write.hasError());

  auto scan = scanPending();
  ASSERT_OK(scan);
  ASSERT_EQ(scan->items.size(), 1u);
  const auto &item = scan->items[0];
  EXPECT_EQ(item.record.kind, PendingKind::kAllocation);
  EXPECT_EQ(item.record.checkMode, PendingCheckMode::kAllKeys);
  EXPECT_TRUE(item.record.keys.empty());
  EXPECT_EQ(item.record.chunkUuids.size(), 1u);
  auto raw = readRecord(item.pendingChunkId);
  ASSERT_OK(raw);
  ASSERT_TRUE(raw->found);
  EXPECT_LE(raw->data.size(), kInlineValueMaxSize);
  EXPECT_LE(raw->data.size(), bkvConfig_.key_max_meta_chunk_size());
}

TEST_F(BlobKvPendingMaintenanceTest, FullInspectionIsReadOnlyAndCountsCurrentReferences) {
  const auto uuid = Uuid::random();
  const auto task = Uuid::random();
  const std::string key = "inspection-owner";
  const std::string missing = "inspection-unpublished-owner";
  ChunkFooter footer;
  footer.tablePrefix = table_.asStringView();
  footer.createTimestampUs = 123;
  footer.entries = {{.key = key, .offset = 0, .size = 64}, {.key = missing, .offset = 64, .size = 32}};
  writeFooterBlob(uuid, footer);
  writePending(task, makePendingForChunk(uuid));
  const auto pendingId = makePendingChunkId(table_, task);
  auto pendingBefore = readRecord(pendingId);
  ASSERT_OK(pendingBefore);

  // Footer/task timestamps never override current metadata, including tombstones and newer locations.
  for (size_t state = 0; state < 4; ++state) {
    SCOPED_TRACE(state);
    if (state == 0) removeMeta(key);
    if (state == 1) writeMeta(key, referenceTo(uuid, 0, 64));
    if (state == 2) writeMeta(key, KeyRecord{.tombstone = true});
    if (state == 3) writeMeta(key, referenceTo(Uuid::random(), 0, 64));
    auto before = readRecord(makeMetaChunkId(table_, key));
    ASSERT_OK(before);
    auto request = inspectionRequest(uuid, {key});
    auto seen = inspect(request);
    ASSERT_OK(seen);
    EXPECT_TRUE(seen->status.isOK()) << seen->status.describe();
    EXPECT_EQ(seen->references.state, state == 1 ? ReferenceState::kReferenced : ReferenceState::kUnreferenced);
    EXPECT_EQ(seen->references.liveBytes, state == 1 ? 64u : 0u);
    EXPECT_EQ(seen->references.numKeysChecked, 2u);
    // The unrelated missing Footer member is never retired by this key's hint.
    EXPECT_EQ(seen->references.unreferencedHintEntries, std::vector<uint64_t>{state == 1 ? 0u : 1u});
    expectUnchanged(makeMetaChunkId(table_, key), *before);
    expectUnchanged(pendingId, *pendingBefore);
    auto absent = readRecord(makeMetaChunkId(table_, missing));
    ASSERT_OK(absent);
    EXPECT_FALSE(absent->found);
  }
  expectBlobExists(uuid, true);
}

TEST_F(BlobKvPendingMaintenanceTest, HintFirstReusesReadsAndDoesNotClaimCompleteUsage) {
  const auto uuid = Uuid::random();
  const std::string hint = "inspection-hint";
  const std::string other = "inspection-other-owner";
  ChunkFooter footer;
  footer.tablePrefix = table_.asStringView();
  footer.entries = {{.key = hint, .offset = 0, .size = 64}, {.key = other, .offset = 64, .size = 64}};
  writeFooterBlob(uuid, footer);
  writeMeta(hint, referenceTo(uuid, 0, 64));
  writeRaw(other, "invalid metadata");
  ReadCounts counts;
  observeReads(counts);
  auto request = inspectionRequest(uuid, {hint});
  request.checkMode = PendingCheckMode::kHintKeysFirst;
  auto shortcut = inspect(request);
  ASSERT_OK(shortcut);
  EXPECT_TRUE(shortcut->status.isOK());
  EXPECT_EQ(shortcut->references.state, ReferenceState::kReferenced);
  EXPECT_FALSE(shortcut->references.liveBytes);
  EXPECT_FALSE(shortcut->footerOffsets);
  EXPECT_EQ(counts.footers, 0u);
  EXPECT_EQ(counts.keys.size(), 1u);

  request.checkMode = PendingCheckMode::kAllKeys;
  auto corrupt = inspect(request);
  ASSERT_OK(corrupt);
  EXPECT_FALSE(corrupt->status.isOK());
  EXPECT_EQ(corrupt->references.state, ReferenceState::kReferenced);
  EXPECT_FALSE(corrupt->references.liveBytes);

  removeMeta(hint);
  writeMeta(other, referenceTo(uuid, 64, 64));
  request.checkMode = PendingCheckMode::kHintKeysFirst;
  counts = {};
  auto full = inspect(request);
  ASSERT_OK(full);
  EXPECT_TRUE(full->status.isOK());
  EXPECT_EQ(full->references.liveBytes, 64u);
  EXPECT_EQ(counts.footers, 1u);
  EXPECT_EQ(counts.keys.at(hint), 1u);
  EXPECT_EQ(counts.keys.at(other), 1u);

  keys().TEST_setBatchReadError(Status(StorageClientCode::kTimeout));
  auto failed = inspect(request);
  keys().TEST_setBatchReadError(std::nullopt);
  ASSERT_OK(failed);
  EXPECT_FALSE(failed->status.isOK());
  EXPECT_FALSE(failed->references.liveBytes);
}

TEST_F(BlobKvPendingMaintenanceTest, InvalidFooterOrReferencesNeverEstablishZeroUsage) {
  const std::string key = "invalid-inspection-owner";
  const std::string other = "invalid-inspection-other";
  for (size_t fault = 0; fault < 6; ++fault) {
    SCOPED_TRACE(fault);
    const auto uuid = Uuid::random();
    ChunkFooter footer;
    footer.tablePrefix = table_.asStringView();
    footer.entries = {{.key = key, .offset = 0, .size = 64}, {.key = other, .offset = 64, .size = 64}};
    if (fault == 1) footer.tablePrefix = Uuid::random().asString();
    if (fault == 2) footer.entries[1].offset = 32;
    if (fault == 3) footer.entries[1].offset = bkvConfig_.chunk_size();
    if (fault == 0) {
      writeFooterBlob(uuid, std::nullopt);
    } else {
      writeFooterBlob(uuid, footer);
    }
    writeMeta(key, referenceTo(uuid, 0, 64));
    if (fault == 4) writeMeta(other, referenceTo(uuid, 32, 64));
    if (fault == 5) writeMeta(other, referenceTo(uuid, bkvConfig_.chunk_size(), 1));
    auto seen = inspect(inspectionRequest(uuid, {key, other}));
    ASSERT_OK(seen);
    EXPECT_FALSE(seen->status.isOK());
    EXPECT_EQ(seen->references.state, ReferenceState::kReferenced);
    EXPECT_FALSE(seen->references.liveBytes);
    expectBlobExists(uuid, true);
  }
}

TEST_F(BlobKvPendingMaintenanceTest, HistoricalRoutesAndMissingDataPreserveReferenceEvidence) {
  const auto uuid = Uuid::random();
  const std::string key = "historical-route-owner";
  ChunkFooter footer;
  footer.tablePrefix = table_.asStringView();
  footer.entries = {{.key = key, .offset = 0, .size = 64}};
  writeFooterBlob(uuid, footer);
  auto request = inspectionRequest(uuid, {key});
  auto latest = appendHddChainTable(chunkStore_->chains());
  ASSERT_OK(latest);
  auto owner = referenceTo(uuid, 0, 64);
  owner.chunkChainTableVersion = latest->toUnderType();
  writeMeta(key, owner);
  auto sameChain = inspect(request);
  ASSERT_OK(sameChain);
  EXPECT_TRUE(sameChain->status.isOK());
  EXPECT_EQ(sameChain->references.liveBytes, 64u);
  for (uint32_t version : {0u, std::numeric_limits<uint32_t>::max()}) {
    auto invalidRequest = request;
    invalidRequest.version = flat::ChainTableVersion(version);
    ASSERT_ERROR(inspect(invalidRequest), StorageClientCode::kRoutingError);
    owner.chunkChainTableVersion = version;
    writeMeta(key, owner);
    auto unknownRoute = inspect(request);
    ASSERT_OK(unknownRoute);
    EXPECT_EQ(unknownRoute->references.state, ReferenceState::kReferenced);
    EXPECT_EQ(unknownRoute->status.code(), StorageClientCode::kRoutingError);
    EXPECT_FALSE(unknownRoute->references.liveBytes);
  }
  owner.chunkChainTableId = static_cast<uint32_t>(kSsdTableId);
  owner.chunkChainTableVersion = 1;
  writeMeta(key, owner);
  auto differentChain = inspect(request);
  ASSERT_OK(differentChain);
  EXPECT_EQ(differentChain->status.code(), StatusCode::kDataCorruption);
  EXPECT_EQ(differentChain->references.state, ReferenceState::kReferenced);
  EXPECT_FALSE(differentChain->references.liveBytes);

  writeMeta(key, referenceTo(uuid, 0, 64));
  removeBlob(uuid);
  auto missing = inspect(request);
  ASSERT_OK(missing);
  EXPECT_TRUE(missing->hddMissing);
  EXPECT_TRUE(missing->referencedDataMissing);
  EXPECT_FALSE(missing->status.isOK());
  EXPECT_FALSE(missing->references.liveBytes);

  // Without a Footer or hints this API cannot discover dangling references elsewhere.
  request.keys.clear();
  auto noHints = inspect(request);
  ASSERT_OK(noHints);
  EXPECT_TRUE(noHints->hddMissing);
  EXPECT_FALSE(noHints->referencedDataMissing);
  EXPECT_EQ(noHints->references.numKeysChecked, 0u);
  EXPECT_EQ(noHints->references.state, ReferenceState::kUnknown);
  EXPECT_FALSE(noHints->references.liveBytes);
}

TEST_F(BlobKvPendingMaintenanceTest, InspectionHonorsFooterBudgetAndDeadline) {
  const auto uuid = Uuid::random();
  const std::string key = "historical-footer-budget";
  const uint64_t size = bkvConfig_.chunkDataCapacity();
  ChunkFooter footer;
  footer.tablePrefix = table_.asStringView();
  footer.entries = {{.key = key, .offset = 0, .size = size}};
  writeFooterBlob(uuid, footer);
  writeMeta(key, referenceTo(uuid, 0, size));
  auto config = bkvConfig_.clone();
  config.set_footer_reserved(bkvConfig_.footer_reserved() + 256_KB);
  auto request = inspectionRequest(uuid, {});
  auto seen = folly::coro::blockingWait(
      inspectChunk(keys(), *chunkStore_, *bufferAllocator_, table_, request, config, {}, Deadline::infinite()));
  ASSERT_OK(seen);
  EXPECT_TRUE(seen->status.isOK()) << seen->status.describe();
  EXPECT_EQ(seen->references.liveBytes, size);

  ChunkBufAllocator blocked(bkvConfig_.chunk_size(), bkvConfig_.chunk_size());
  auto held = blocked.tryAlloc();
  ASSERT_TRUE(held);
  for (uint64_t timeout : {0u, 1000u}) {
    auto failed = folly::coro::blockingWait(
        inspectChunk(keys(), *chunkStore_, blocked, table_, request, config, {}, Deadline::fromTimeout(timeout)));
    ASSERT_ERROR(failed, StorageClientCode::kTimeout);
  }
}

}  // namespace hf3fs::testing
