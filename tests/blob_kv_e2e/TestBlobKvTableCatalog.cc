#include <algorithm>
#include <chrono>
#include <fmt/core.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/coro/Collect.h>
#include <thread>

#include "client/blob_kv/TableCatalog.h"
#include "common/utils/Duration.h"
#include "tests/blob_kv_e2e/BlobKvE2EFixture.h"

namespace hf3fs::testing {
namespace {

using BlobKvCatalogTest = BlobKvE2EFixture;
using namespace blob_kv;

TEST_F(BlobKvCatalogTest, DistributedPagesAndErrors) {
  auto &store = keys();
  TableCatalog catalog(store);
  const flat::UserInfo user(flat::Uid(0), flat::Gid(0));
  const auto deadline = Deadline::infinite();
  TableRecord record;
  record.keyCluster = record.chunkCluster = clusterId();
  record.keyChainTableId = kSsdTableId.toUnderType();
  record.chunkChainTableId = kHddTableId.toUnderType();
  record.keyChainTableVersion = record.chunkChainTableVersion = 1;
  record.keyChainMapper = record.chunkChainMapper = "hash_v1";
  record.chunkSize = bkvConfig_.chunk_size();
  record.footerReserved = bkvConfig_.footer_reserved();
  record.maxValueSize = bkvConfig_.max_value_size();
  record.createdAtUs = UtcTime::now().toMicroseconds();
  constexpr size_t kTables = 12;
  folly::F14FastMap<std::string, Uuid> tables;
  for (size_t i = 0; i < kTables; ++i) {
    record.name = fmt::format("catalog-{}", i);
    record.id = Uuid::random();
    ASSERT_OK(folly::coro::blockingWait(catalog.create(record, user, deadline)));
    tables.emplace(record.name, record.id);
  }
  auto opened = folly::coro::blockingWait(catalog.open(record.name, user, deadline));
  ASSERT_OK(opened);
  EXPECT_EQ(opened->id, record.id);
  auto duplicate = record;
  duplicate.id = Uuid::random();
  EXPECT_EQ(folly::coro::blockingWait(catalog.create(duplicate, user, deadline)).error().code(),
            StorageClientCode::kChunkAlreadyExists);
  // A taken name leaves no statistics under the fresh UUID.
  ASSERT_ERROR(folly::coro::blockingWait(catalog.readStats(duplicate.id, user, deadline)),
               StorageClientCode::kChunkNotFound);
  TableStatsRecord stats{.startedAtUs = 1, .completedAtUs = 2};
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(record.id, stats, user, deadline)));

  // Exercise both serial and parallel scans, including unfinished chains.
  // The catalog is shared by the binary, so other tests' tables may also be listed.
  for (uint32_t concurrency : {1, 2}) {
    folly::F14FastSet<std::string> seen;
    std::string cursor;
    size_t pages = 0;
    do {
      auto page = folly::coro::blockingWait(catalog.list(cursor, 3, concurrency, user, deadline, {}));
      ASSERT_OK(page);
      // Full pages with unique names bound the scan.
      if (!page->next.empty()) ASSERT_EQ(page->tables.size(), 3);
      ASSERT_LE(page->tables.size(), 3);
      for (const auto &table : page->tables) ASSERT_TRUE(seen.insert(table.name).second);
      cursor = std::move(page->next);
      ++pages;
    } while (!cursor.empty());
    EXPECT_LE(pages, seen.size() / 3 + 1);
    for (const auto &[name, id] : tables) EXPECT_TRUE(seen.contains(name)) << name;
  }
  EXPECT_FALSE(folly::coro::blockingWait(catalog.list("invalid-cursor", 3, 2, user, deadline, {})));
  EXPECT_FALSE(folly::coro::blockingWait(catalog.list("", 0, 2, user, deadline, {})));
  EXPECT_FALSE(folly::coro::blockingWait(catalog.list("", 3, 0, user, deadline, {})));
  EXPECT_EQ(folly::coro::blockingWait(catalog.list("", 3, 2, user, Deadline::fromTimeout(0), {})).error().code(),
            StorageClientCode::kTimeout);

  const auto oldId = record.id;
  // Leak sweep progress: created once, then replaced by CAS; removing the table removes it too.
  auto unswept = folly::coro::blockingWait(catalog.readLeakSweep(oldId, user, deadline));
  ASSERT_OK(unswept);
  EXPECT_FALSE(unswept->record.has_value());
  TableLeakSweepRecord progress{.intervalUs = 1,
                                .current = {.startedAtUs = 2, .cursors = {{.chainId = 3, .end = "e"}}}};
  auto created = folly::coro::blockingWait(catalog.writeLeakSweep(oldId, progress, {}, user, deadline));
  ASSERT_OK(created);
  EXPECT_FALSE(folly::coro::blockingWait(catalog.writeLeakSweep(oldId, progress, {}, user, deadline)));
  progress.current = {};
  ASSERT_OK(folly::coro::blockingWait(catalog.writeLeakSweep(oldId, progress, *created, user, deadline)));
  auto swept = folly::coro::blockingWait(catalog.readLeakSweep(oldId, user, deadline));
  ASSERT_OK(swept);
  ASSERT_TRUE(swept->record.has_value());
  EXPECT_EQ(serde::serialize(*swept->record), serde::serialize(progress));
  EXPECT_FALSE(folly::coro::blockingWait(catalog.remove(record.name, Uuid::random(), user, deadline)));
  ASSERT_OK(folly::coro::blockingWait(catalog.readStats(oldId, user, deadline)));
  ASSERT_OK(folly::coro::blockingWait(catalog.remove(record.name, oldId, user, deadline)));
  ASSERT_ERROR(folly::coro::blockingWait(catalog.readStats(oldId, user, deadline)), StorageClientCode::kChunkNotFound);
  swept = folly::coro::blockingWait(catalog.readLeakSweep(oldId, user, deadline));
  ASSERT_OK(swept);
  EXPECT_FALSE(swept->record.has_value());
  EXPECT_EQ(folly::coro::blockingWait(catalog.open(record.name, user, deadline)).error().code(),
            StorageClientCode::kChunkNotFound);
  record.id = Uuid::random();
  ASSERT_OK(folly::coro::blockingWait(catalog.create(record, user, deadline)));
  tables[record.name] = record.id;
  // A new table starts its stats journal from zero counts.
  auto journal = folly::coro::blockingWait(catalog.readStats(record.id, user, deadline));
  ASSERT_OK(journal);
  EXPECT_EQ(journal->stats.liveKeys, 0);
  ASSERT_TRUE(journal->journal.has_value());
  EXPECT_EQ(journal->journal->startedAtUs, static_cast<int64_t>(record.createdAtUs));
  EXPECT_FALSE(folly::coro::blockingWait(catalog.remove(record.name, oldId, user, deadline)));
  auto recreated = folly::coro::blockingWait(catalog.open(record.name, user, deadline));
  ASSERT_OK(recreated);
  EXPECT_EQ(recreated->id, record.id);

  store.TEST_setListChunksError(Status(StatusCode::kIOError));
  EXPECT_EQ(folly::coro::blockingWait(catalog.list("", 3, 2, user, deadline, {})).error().code(), StatusCode::kIOError);
  store.TEST_setListChunksError(std::nullopt);
  store.TEST_setBatchReadError(Status(StatusCode::kIOError));
  EXPECT_EQ(folly::coro::blockingWait(catalog.list("", 3, 2, user, deadline, {})).error().code(), StatusCode::kIOError);
  store.TEST_setBatchReadError(std::nullopt);

  // Strict listing fails on a corrupt TableByName entry; `onCorrupt` reports and skips only that entry.
  auto badKey = tableCatalogKey("corrupt-catalog-entry");
  ASSERT_OK(badKey);
  const std::string badPayload = "corrupt";
  KeyStore::WriteOp badWrite{.chunkId = *badKey,
                             .data = {reinterpret_cast<const uint8_t *>(badPayload.data()), badPayload.size()},
                             .failIfExists = true};
  const Uuid catalogRouting{{static_cast<uint8_t>(storage::ChunkIdPrefix::BlobKvCatalog)}};
  ASSERT_OK(folly::coro::blockingWait(store.batchWrite(catalogRouting, {&badWrite, 1}, user, deadline)));
  ASSERT_ERROR(folly::coro::blockingWait(catalog.list("", kMaxCatalogPageSize, 2, user, deadline, {})),
               StatusCode::kDataCorruption);
  size_t corruptCount = 0;
  auto skipped = folly::coro::blockingWait(
      catalog.list("", kMaxCatalogPageSize, 2, user, deadline, [&](const ChunkId &key, const Status &err) {
        EXPECT_EQ(key, *badKey);
        EXPECT_EQ(err.code(), StatusCode::kDataCorruption);
        ++corruptCount;
      }));
  ASSERT_OK(skipped);
  EXPECT_EQ(corruptCount, 1u);
  KeyStore::RemoveOp cleanCorrupt{.chunkId = *badKey, .result = Status::OK};
  ASSERT_OK(folly::coro::blockingWait(store.batchRemove(catalogRouting, {&cleanCorrupt, 1}, user, deadline)));

  for (const auto &[name, id] : tables) ASSERT_OK(folly::coro::blockingWait(catalog.remove(name, id, user, deadline)));
}

TEST_F(BlobKvCatalogTest, StatsKeepNewestScanStart) {
  auto &store = keys();
  TableCatalog catalog(store);
  const auto table = Uuid::random();
  const flat::UserInfo user{};
  const auto deadline = Deadline::infinite();
  ASSERT_ERROR(folly::coro::blockingWait(catalog.readStats(table, user, deadline)), StorageClientCode::kChunkNotFound);
  TableStatsRecord older{.startedAtUs = 10, .completedAtUs = 40, .stats = {.liveKeys = 1}};
  TableStatsRecord newer{.startedAtUs = 20, .completedAtUs = 30, .stats = {.liveKeys = 2}};
  auto results = folly::coro::blockingWait(folly::coro::collectAll(catalog.updateStats(table, older, user, deadline),
                                                                   catalog.updateStats(table, newer, user, deadline)));
  ASSERT_OK(std::get<0>(results));
  ASSERT_OK(std::get<1>(results));
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(table, older, user, deadline)));
  older.startedAtUs = newer.startedAtUs;
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(table, older, user, deadline)));
  auto saved = folly::coro::blockingWait(catalog.readStats(table, user, deadline));
  ASSERT_OK(saved);
  EXPECT_EQ(serde::serialize(*saved), serde::serialize(newer));

  store.TEST_setBatchReadError(Status(StatusCode::kIOError));
  newer.startedAtUs = 50;
  ASSERT_ERROR(folly::coro::blockingWait(catalog.updateStats(table, newer, user, deadline)), StatusCode::kIOError);
  store.TEST_setBatchReadError(std::nullopt);
  auto unchanged = folly::coro::blockingWait(catalog.readStats(table, user, deadline));
  ASSERT_OK(unchanged);
  EXPECT_EQ(serde::serialize(*unchanged), serde::serialize(*saved));
  newer.completedAtUs = 60;
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(table, newer, user, deadline)));
  auto updated = folly::coro::blockingWait(catalog.readStats(table, user, deadline));
  ASSERT_OK(updated);
  EXPECT_EQ(serde::serialize(*updated), serde::serialize(newer));

  // A malformed observation can be replaced without changing the table itself.
  constexpr Uuid catalogRouting = {{static_cast<uint8_t>(storage::ChunkIdPrefix::BlobKvCatalog)}};
  std::string key{static_cast<char>(storage::ChunkIdPrefix::BlobKvCatalog),
                  static_cast<char>(CatalogKeyKind::TableStats)};
  key.append(table.asStringView());
  const std::string malformed = "\x80";
  KeyStore::WriteOp op{.chunkId = ChunkId(std::move(key)),
                       .data = {reinterpret_cast<const uint8_t *>(malformed.data()), malformed.size()}};
  ASSERT_OK(folly::coro::blockingWait(store.batchWrite(catalogRouting, {&op, 1}, user, deadline)));
  ASSERT_TRUE(op.result) << op.result.describe();
  ASSERT_ERROR(folly::coro::blockingWait(catalog.readStats(table, user, deadline)), StatusCode::kDataCorruption);
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(table, newer, user, deadline)));
  auto repaired = folly::coro::blockingWait(catalog.readStats(table, user, deadline));
  ASSERT_OK(repaired);
  EXPECT_EQ(serde::serialize(*repaired), serde::serialize(newer));

  // A scan's journal starts one only for a table without it; an existing journal is kept.
  auto upgrade = newer;
  upgrade.startedAtUs = 70;
  upgrade.journal = TableStatsJournal{.startedAtUs = 70, .lastMergedAtUs = 80};
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(table, upgrade, user, deadline)));
  auto later = upgrade;
  later.startedAtUs = 90;
  later.journal = TableStatsJournal{.startedAtUs = 90, .lastMergedAtUs = 90};
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(table, later, user, deadline)));
  auto journaled = folly::coro::blockingWait(catalog.readStats(table, user, deadline));
  ASSERT_OK(journaled);
  EXPECT_EQ(journaled->startedAtUs, 90);
  ASSERT_TRUE(journaled->journal.has_value());
  EXPECT_EQ(journaled->journal->startedAtUs, 70);
}

TEST_F(BlobKvCatalogTest, IncreaseMaxValueSize) {
  auto &store = keys();
  TableCatalog catalog(store);
  const flat::UserInfo user{};
  const Deadline deadline = Deadline::fromTimeout((30_s).asUs().count());
  TableRecord record{.id = Uuid::random(),
                     .name = "catalog-increase-value-size",
                     .keyCluster = std::string(clusterId()),
                     .chunkCluster = std::string(clusterId()),
                     .keyChainTableId = kSsdTableId.toUnderType(),
                     .keyChainTableVersion = 1,
                     .chunkChainTableId = kHddTableId.toUnderType(),
                     .chunkChainTableVersion = 1,
                     .keyChainMapper = "hash_v1",
                     .chunkChainMapper = "hash_v1",
                     .chunkSize = bkvConfig_.chunk_size(),
                     .footerReserved = bkvConfig_.footer_reserved(),
                     .maxValueSize = 256_MB,
                     .createdAtUs = uint64_t(UtcTime::now().toMicroseconds())};
  ASSERT_OK(folly::coro::blockingWait(catalog.create(record, user, deadline)));
  const auto scanStart = static_cast<int64_t>(record.createdAtUs) + 1;
  ASSERT_OK(folly::coro::blockingWait(catalog.updateStats(
      record.id,
      {.startedAtUs = scanStart, .completedAtUs = scanStart + 1, .stats = {.liveKeys = 3}, .journal = std::nullopt},
      user,
      deadline)));
  auto stats = folly::coro::blockingWait(catalog.readStats(record.id, user, deadline));
  ASSERT_OK(stats);
  ASSERT_ERROR(
      folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, Uuid::random(), 1_GB, user, deadline)),
      StatusCode::kInvalidArg);
  ASSERT_ERROR(folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, record.id, 128_MB, user, deadline)),
               StatusCode::kInvalidArg);

  auto updates = folly::coro::blockingWait(
      folly::coro::collectAll(catalog.increaseMaxValueSize(record.name, record.id, 512_MB, user, deadline),
                              catalog.increaseMaxValueSize(record.name, record.id, 1_GB, user, deadline)));
  for (const auto *result : {&std::get<0>(updates), &std::get<1>(updates)}) {
    EXPECT_TRUE(*result || KeyStore::isWriteConflict(result->error()) ||
                result->error().code() == StatusCode::kInvalidArg);
  }
  auto saved = folly::coro::blockingWait(catalog.open(record.name, user, deadline));
  ASSERT_OK(saved);
  if (std::get<1>(updates)) EXPECT_EQ(saved->maxValueSize, uint64_t(1_GB));
  ASSERT_OK(folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, record.id, 1_GB, user, deadline)));
  ASSERT_OK(folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, record.id, 1_GB, user, deadline)));
  saved = folly::coro::blockingWait(catalog.open(record.name, user, deadline));
  ASSERT_OK(saved);
  record.maxValueSize = 1_GB;
  EXPECT_EQ(serde::serialize(*saved), serde::serialize(record));
  auto savedStats = folly::coro::blockingWait(catalog.readStats(record.id, user, deadline));
  ASSERT_OK(savedStats);
  EXPECT_EQ(serde::serialize(*savedStats), serde::serialize(*stats));

  store.TEST_setBatchReadError(Status(StatusCode::kIOError));
  ASSERT_ERROR(folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, record.id, 2_GB, user, deadline)),
               StatusCode::kIOError);
  store.TEST_setBatchReadError(std::nullopt);
  saved = folly::coro::blockingWait(catalog.open(record.name, user, deadline));
  ASSERT_OK(saved);
  EXPECT_EQ(serde::serialize(*saved), serde::serialize(record));

  ASSERT_OK(folly::coro::blockingWait(catalog.remove(record.name, record.id, user, deadline)));
  ASSERT_ERROR(folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, record.id, 2_GB, user, deadline)),
               StorageClientCode::kChunkNotFound);
  const Uuid oldId = record.id;
  record.id = Uuid::random();
  ASSERT_OK(folly::coro::blockingWait(catalog.create(record, user, deadline)));
  ASSERT_ERROR(folly::coro::blockingWait(catalog.increaseMaxValueSize(record.name, oldId, 2_GB, user, deadline)),
               StatusCode::kInvalidArg);
  ASSERT_OK(folly::coro::blockingWait(catalog.remove(record.name, record.id, user, deadline)));
}

TEST_F(BlobKvCatalogTest, TableLifecycle) {
  TableCatalog catalog(keys());
  const flat::UserInfo user{};
  const Deadline deadline = Deadline::fromTimeout((30_s).asUs().count());
  const auto run = [](auto task) { return folly::coro::blockingWait(std::move(task)); };
  TableRecord record;
  record.id = Uuid::random();
  record.name = "catalog-lifecycle";
  record.keyCluster = record.chunkCluster = clusterId();
  record.keyChainTableId = kSsdTableId.toUnderType();
  record.chunkChainTableId = kHddTableId.toUnderType();
  record.keyChainTableVersion = record.chunkChainTableVersion = 1;
  record.keyChainMapper = record.chunkChainMapper = "hash_v1";
  record.chunkSize = bkvConfig_.chunk_size();
  record.footerReserved = bkvConfig_.footer_reserved();
  record.maxValueSize = bkvConfig_.max_value_size();
  record.createdAtUs = uint64_t(UtcTime::now().toMicroseconds());
  ASSERT_OK(run(catalog.create(record, user, deadline)));
  const auto stateOf = [&](std::string_view name) {
    auto opened = run(catalog.open(name, user, deadline));
    return opened ? std::optional<TableState>(opened->lifecycle.state) : std::nullopt;
  };

  // Archive and unarchive check the UUID and the state.
  ASSERT_ERROR(run(catalog.archive(record.name, Uuid::random(), user, deadline)), StatusCode::kInvalidArg);
  ASSERT_ERROR(run(catalog.unarchive(record.name, record.id, user, deadline)), StatusCode::kInvalidArg);
  auto archived = run(catalog.archive(record.name, record.id, user, deadline));
  ASSERT_OK(archived);
  EXPECT_EQ(archived->lifecycle.state, TableState::kArchived);
  EXPECT_EQ(stateOf(record.name), TableState::kArchived);
  ASSERT_ERROR(run(catalog.archive(record.name, record.id, user, deadline)), StatusCode::kInvalidArg);
  auto unarchived = run(catalog.unarchive(record.name, record.id, user, deadline));
  ASSERT_OK(unarchived);
  EXPECT_TRUE(isActive(*unarchived));
  EXPECT_EQ(stateOf(record.name), TableState::kActive);

  // Delete keeps the record under its name as kDeleted until purged, and waits at least kMinDeleteRetention.
  ASSERT_ERROR(run(catalog.deleteTable(record.name, record.id, 1_min, user, deadline)), StatusCode::kInvalidArg);
  ASSERT_ERROR(run(catalog.markPurged(record.name, record.id, user, deadline)), StatusCode::kInvalidArg);
  ASSERT_OK(run(catalog.archive(record.name, record.id, user, deadline)));  // Archived tables can be deleted too.
  auto deleted = run(catalog.deleteTable(record.name, record.id, kMinDeleteRetention, user, deadline));
  ASSERT_OK(deleted);
  EXPECT_EQ(deleted->lifecycle.state, TableState::kDeleted);
  EXPECT_EQ(deleted->lifecycle.expireAtUs, deleted->lifecycle.sinceUs + uint64_t(kMinDeleteRetention.asUs().count()));
  ASSERT_ERROR(run(catalog.deleteTable(record.name, record.id, kMinDeleteRetention, user, deadline)),
               StatusCode::kInvalidArg);
  ASSERT_ERROR(run(catalog.markPurged(record.name, record.id, user, deadline)), StatusCode::kInvalidArg);

  // While deleted, the name remains reserved; undelete flips it back to active on matching UUID.
  auto duplicate = record;
  duplicate.id = Uuid::random();
  ASSERT_ERROR(run(catalog.create(duplicate, user, deadline)), StorageClientCode::kChunkAlreadyExists);
  ASSERT_ERROR(run(catalog.undelete(record.name, Uuid::random(), user, deadline)), StatusCode::kInvalidArg);
  auto restored = run(catalog.undelete(record.name, record.id, user, deadline));
  ASSERT_OK(restored);
  EXPECT_TRUE(isActive(*restored));

  // Purge and `removePurged` wait for `expireAtUs` and require `kPurged`.
  catalog.TEST_setMinDeleteRetention(20_ms);
  ASSERT_OK(run(catalog.deleteTable(record.name, record.id, 7_d, user, deadline)));
  ASSERT_ERROR(run(catalog.markPurged(record.name, record.id, user, deadline)), StatusCode::kInvalidArg);
  ASSERT_ERROR(
      run(catalog.removePurged(record.name, record.id, {.hddBlobsRemoved = 0, .ssdRecordsRemoved = 0}, user, deadline)),
      StatusCode::kInvalidArg);
  ASSERT_OK(run(catalog.undelete(record.name, record.id, user, deadline)));

  // Concurrent undelete and markPurged are single-key ETag CAS updates on the same record, so exactly one wins.
  catalog.TEST_setMinDeleteRetention(1_ms);
  ASSERT_OK(run(catalog.deleteTable(record.name, record.id, 1_ms, user, deadline)));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  auto raced = run(folly::coro::collectAll(catalog.undelete(record.name, record.id, user, deadline),
                                           catalog.markPurged(record.name, record.id, user, deadline)));
  ASSERT_NE(bool(std::get<0>(raced)), bool(std::get<1>(raced)));
  if (std::get<0>(raced)) {
    ASSERT_OK(run(catalog.deleteTable(record.name, record.id, 1_ms, user, deadline)));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  // Once expired, markPurged is idempotent and blocks undelete; removePurged drops the Catalog entry and frees name.
  auto purged = run(catalog.markPurged(record.name, record.id, user, deadline));
  ASSERT_OK(purged);
  EXPECT_EQ(purged->lifecycle.state, TableState::kPurged);
  EXPECT_GE(purged->lifecycle.sinceUs, purged->lifecycle.expireAtUs);
  ASSERT_OK(run(catalog.markPurged(record.name, record.id, user, deadline)));
  ASSERT_ERROR(run(catalog.undelete(record.name, record.id, user, deadline)), StatusCode::kInvalidArg);
  const Uuid firstId = record.id;
  ASSERT_OK(
      run(catalog.removePurged(record.name, firstId, {.hddBlobsRemoved = 3, .ssdRecordsRemoved = 5}, user, deadline)));
  ASSERT_ERROR(run(catalog.open(record.name, user, deadline)), StorageClientCode::kChunkNotFound);

  // Recreate under the same name with a new UUID: event history retains both generations in newest-first order.
  record.id = Uuid::random();
  ASSERT_OK(run(catalog.create(record, user, deadline)));
  ASSERT_OK(run(catalog.increaseMaxValueSize(record.name, record.id, 1_GB, user, deadline)));
  ASSERT_OK(run(catalog.increaseMaxValueSize(record.name, record.id, 1_GB, user, deadline)));  // No-op: no event.

  // Corrupt event payload under TableEvent prefix is skipped without breaking event or table listing.
  auto corruptKey = TableEventLog::makeKey(UuidV7::generate(UtcTime::fromMicroseconds(1)));
  ASSERT_OK(corruptKey);
  const std::string badBytes = "corrupt";
  KeyStore::WriteOp corrupt{.chunkId = std::move(*corruptKey),
                            .data = {reinterpret_cast<const uint8_t *>(badBytes.data()), badBytes.size()},
                            .failIfExists = true};
  ASSERT_OK(run(keys().batchWrite(kCatalogTableRouting, {&corrupt, 1}, user, deadline)));

  auto byName =
      run(catalog.events().list({.tableName = record.name, .tableId = std::nullopt, .limit = 0, .concurrency = 4},
                                user,
                                deadline));
  ASSERT_OK(byName);
  ASSERT_GE(byName->size(), 4u);
  EXPECT_EQ((*byName)[0].kind, TableEventKind::kIncreaseMaxValueSize);
  EXPECT_EQ((*byName)[0].tableId, record.id);
  EXPECT_EQ((*byName)[0].detail, "256MB->1GB");
  EXPECT_EQ((*byName)[1].kind, TableEventKind::kCreate);
  EXPECT_EQ((*byName)[1].tableId, record.id);
  EXPECT_EQ((*byName)[2].kind, TableEventKind::kRemove);
  EXPECT_EQ((*byName)[2].tableId, firstId);
  EXPECT_EQ((*byName)[2].detail, "hdd_blobs_removed=3 ssd_records_removed=5");
  EXPECT_EQ((*byName)[3].kind, TableEventKind::kMarkPurged);
  EXPECT_EQ((*byName)[3].tableId, firstId);
  for (size_t i = 1; i < byName->size(); ++i) {
    EXPECT_GT((*byName)[i - 1].eventId, (*byName)[i].eventId);
    EXPECT_GE((*byName)[i - 1].timestampUs, (*byName)[i].timestampUs);
  }

  auto firstGen =
      run(catalog.events().list({.tableName = {}, .tableId = firstId, .limit = 20, .concurrency = 4}, user, deadline));
  ASSERT_OK(firstGen);
  ASSERT_GE(firstGen->size(), 3u);
  EXPECT_EQ(firstGen->front().kind, TableEventKind::kRemove);
  EXPECT_EQ(firstGen->back().kind, TableEventKind::kCreate);
  for (const auto &ev : *firstGen) {
    EXPECT_EQ(ev.tableId, firstId);
  }

  auto limited =
      run(catalog.events().list({.tableName = record.name, .tableId = std::nullopt, .limit = 2, .concurrency = 4},
                                user,
                                deadline));
  ASSERT_OK(limited);
  EXPECT_EQ(limited->size(), 2u);

  // Expired caller deadline skips best-effort event write immediately without stalling or recording an entry.
  run(catalog.events().append(TableEventKind::kArchive, record.id, record.name, user, {}, Deadline::fromTimeout(0)));
  auto afterExpired =
      run(catalog.events().list({.tableName = record.name, .tableId = std::nullopt, .limit = 1, .concurrency = 4},
                                user,
                                deadline));
  ASSERT_OK(afterExpired);
  ASSERT_EQ(afterExpired->size(), 1u);
  EXPECT_EQ(afterExpired->front().kind, TableEventKind::kIncreaseMaxValueSize);
  ASSERT_OK(run(catalog.remove(record.name, record.id, user, deadline)));
}

}  // namespace
}  // namespace hf3fs::testing
