#include "client/blob_kv/TableCatalog.h"

#include <algorithm>
#include <array>

#include "client/blob_kv/ChunkFooter.h"
#include "client/blob_kv/Metrics.h"

namespace hf3fs::blob_kv {
namespace {

constexpr char kTableByNamePrefix[] = {static_cast<char>(storage::ChunkIdPrefix::BlobKvCatalog),
                                       static_cast<char>(CatalogKeyKind::TableByName)};

ChunkId tableKey(CatalogKeyKind kind, Uuid table) {
  std::string key{static_cast<char>(storage::ChunkIdPrefix::BlobKvCatalog), static_cast<char>(kind)};
  key.append(table.asStringView());
  return ChunkId(std::move(key));
}

ChunkId tableStatsKey(Uuid table) { return tableKey(CatalogKeyKind::TableStats, table); }

Result<TableStatsRecord> decodeStats(const KeyStore::ReadResult &read) {
  if (!read.found) return makeError(read.status);
  TableStatsRecord record;
  auto decoded =
      serde::deserialize(record, std::string_view(reinterpret_cast<const char *>(read.data.data()), read.data.size()));
  if (!decoded)
    return makeError(StatusCode::kDataCorruption, fmt::format("Unreadable statistics: {}", decoded.error()));
  return record;
}

struct Cursor {
  SERDE_STRUCT_FIELD(chainIndex, Varint32{});
  SERDE_STRUCT_FIELD(end, std::string{});
};

Result<TableRecord> decodeRead(const KeyStore::ReadResult &read, std::string_view name) {
  if (!read.found) return makeError(read.status);
  auto record = decodeTableRecord({reinterpret_cast<const char *>(read.data.data()), read.data.size()});
  RETURN_ON_ERROR(record);
  if (record->name != name) {
    return makeError(StatusCode::kDataCorruption,
                     fmt::format("Catalog key {} holds record for {}", name, record->name));
  }
  return record;
}

uint64_t nowUs() { return static_cast<uint64_t>(UtcTime::now().toMicroseconds()); }

}  // namespace

Result<Void> validateTableName(std::string_view name) {
  if (name.empty() || name.size() > kMaxTableNameBytes || name.find('\0') != name.npos) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("Table name must contain 1..{} bytes and no NUL", kMaxTableNameBytes));
  }
  return Void{};
}

Result<ChunkId> tableCatalogKey(std::string_view name) {
  RETURN_ON_ERROR(validateTableName(name));
  // Termination makes names prefix-free for the engine's inverted-key ordering.
  return ChunkId(std::string(kTableByNamePrefix, sizeof(kTableByNamePrefix)) + std::string(name) + '\0');
}

Result<std::string_view> parseTableCatalogKey(const ChunkId &key) {
  std::string_view bytes = key.data();
  if (!bytes.starts_with(std::string_view(kTableByNamePrefix, sizeof(kTableByNamePrefix)))) {
    return makeError(StatusCode::kInvalidArg, "Not a table catalog key");
  }
  bytes.remove_prefix(sizeof(kTableByNamePrefix));
  if (bytes.empty() || bytes.back() != '\0') {
    return makeError(StatusCode::kInvalidArg, "Unterminated table catalog name");
  }
  bytes.remove_suffix(1);
  RETURN_ON_ERROR(validateTableName(bytes));
  return bytes;
}

std::pair<ChunkId, ChunkId> tableCatalogRange() {
  ChunkId begin(std::string(kTableByNamePrefix, sizeof(kTableByNamePrefix)));
  return {begin, begin.incrementedAsBigEndian()};
}

Result<Void> validateTableRecord(const TableRecord &record) {
  RETURN_ON_ERROR(validateTableName(record.name));
  if (record.id.is_nil() || record.keyCluster.empty() || record.chunkCluster.empty() || record.keyChainTableId == 0 ||
      record.keyChainTableVersion == 0 || record.chunkChainTableId == 0 || record.chunkChainTableVersion == 0 ||
      record.keyChainMapper.empty() || record.chunkChainMapper.empty() || record.createdAtUs == 0) {
    return makeError(StatusCode::kInvalidArg, "Missing table identity or placement");
  }
  RETURN_ON_ERROR(ChunkFooter::validateBudget(record.chunkSize, record.footerReserved));
  if (record.maxValueSize < record.chunkSize - record.footerReserved) {
    return makeError(StatusCode::kInvalidArg, "Invalid table chunk layout");
  }
  if (record.maxInlineMetaChunkSize != 0) {
    if (record.maxInlineMetaChunkSize <= keyRecordMaxSerdeSize({}, /*numLocations=*/0)) {
      return makeError(StatusCode::kInvalidArg, "max_inline_meta_chunk_size is too small to hold any inline value");
    }
    if (!record.features.has(TableFeatures::kInlineValues)) {
      return makeError(StatusCode::kInvalidArg, "max_inline_meta_chunk_size > 0 requires incompat:inline_values");
    }
  }
  if (record.maxKeyLen != 0) {
    if (record.maxKeyLen <= kMaxKeyLen || record.maxKeyLen > kMaxConfigurableKeyLen) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("max_key_len ({}) must be 0 or in ({}, {}]",
                                   record.maxKeyLen,
                                   kMaxKeyLen,
                                   kMaxConfigurableKeyLen));
    }
    if (!record.features.has(TableFeatures::kLongKeys)) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("max_key_len > {} requires incompat:long_keys", kMaxKeyLen));
    }
    const size_t minFooter = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE +
                             ChunkFooter::entryWireSize(record.maxKeyLen, /*tagsWireBytes=*/2, /*multiPart=*/true);
    if (minFooter > record.footerReserved) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("footer_reserved ({}) cannot hold a max_key_len ({}) footer entry ({})",
                                   record.footerReserved,
                                   record.maxKeyLen,
                                   minFooter));
    }
  } else if (record.features.has(TableFeatures::kLongKeys)) {
    return makeError(StatusCode::kInvalidArg, fmt::format("incompat:long_keys requires max_key_len > {}", kMaxKeyLen));
  }
  const auto &lifecycle = record.lifecycle;
  switch (lifecycle.state) {
    case TableState::kActive:
      if (!lifecycle.sinceUs && !lifecycle.expireAtUs) return Void{};
      return makeError(StatusCode::kInvalidArg, "Active table cannot carry lifecycle timestamps");
    case TableState::kArchived:
      if (lifecycle.sinceUs && !lifecycle.expireAtUs) return Void{};
      return makeError(StatusCode::kInvalidArg, "Archived table requires sinceUs and no expireAtUs");
    case TableState::kDeleted:
      if (lifecycle.sinceUs && lifecycle.expireAtUs >= lifecycle.sinceUs) return Void{};
      return makeError(StatusCode::kInvalidArg, "Deleted table requires expireAtUs >= sinceUs > 0");
    case TableState::kPurged:
      if (lifecycle.expireAtUs && lifecycle.sinceUs >= lifecycle.expireAtUs) return Void{};
      return makeError(StatusCode::kInvalidArg, "Purged table requires sinceUs >= expireAtUs > 0");
  }
  return makeError(StatusCode::kInvalidArg, "Unknown table lifecycle state");
}

Result<std::string> encodeTableRecord(const TableRecord &record) {
  RETURN_ON_ERROR(validateTableRecord(record));
  auto bytes = serde::serialize(record);
  if (bytes.size() > kInlineValueMaxSize) {
    return makeError(StatusCode::kInvalidArg, "Table record exceeds inline limit");
  }
  return bytes;
}

Result<TableRecord> decodeTableRecord(std::string_view bytes) {
  if (bytes.size() > kInlineValueMaxSize) {
    return makeError(StatusCode::kDataCorruption, "Table record exceeds inline limit");
  }
  TableRecord record;
  if (auto decoded = serde::deserialize(record, bytes); !decoded) {
    return makeError(StatusCode::kDataCorruption, fmt::format("Unreadable table record: {}", decoded.error()));
  }
  if (auto result = validateTableRecord(record); result.hasError()) {
    return makeError(StatusCode::kDataCorruption, result.error().message());
  }
  return record;
}

Result<TableRecord> prepareTableMaxValueSizeIncrease(TableRecord record,
                                                     Uuid expectedId,
                                                     uint64_t maxValueSize,
                                                     uint32_t keyRecordBudget) {
  RETURN_ON_ERROR(validateTableRecord(record));
  if (record.id != expectedId) {
    return makeError(StatusCode::kInvalidArg, "Table UUID changed; refusing to update Catalog record");
  }
  if (!isActive(record)) return makeError(StatusCode::kInvalidArg, "Table is archived or deleted");
  if (maxValueSize < record.maxValueSize) {
    return makeError(StatusCode::kInvalidArg, "max_value_size cannot be decreased");
  }
  const uint64_t capacity = record.chunkSize - record.footerReserved;
  const uint64_t parts = 1 + (maxValueSize - 1) / capacity;
  if (parts > UINT16_MAX || keyRecordMaxSerdeSize({}, parts) > keyRecordBudget) {
    return makeError(StatusCode::kInvalidArg,
                     "max_value_size requires a KeyRecord larger than key_max_meta_chunk_size");
  }
  record.maxValueSize = maxValueSize;
  return record;
}

Result<TableRecord> prepareTableMaxInlineMetaChunkSize(TableRecord record,
                                                       Uuid expectedId,
                                                       uint32_t maxInlineMetaChunkSize,
                                                       uint32_t keyRecordBudget,
                                                       bool allowExternalMetaChunk) {
  RETURN_ON_ERROR(validateTableRecord(record));
  if (record.id != expectedId) {
    return makeError(StatusCode::kInvalidArg, "Table UUID changed; refusing to update Catalog record");
  }
  if (!isActive(record)) {
    return makeError(StatusCode::kInvalidArg, "Table is archived or deleted");
  }
  if (maxInlineMetaChunkSize != 0) {
    const size_t minOverhead = keyRecordMaxSerdeSize({}, /*numLocations=*/0);
    if (maxInlineMetaChunkSize <= minOverhead) {
      return makeError(
          StatusCode::kInvalidArg,
          fmt::format("max_inline_meta_chunk_size ({}) must be 0 or > {}", maxInlineMetaChunkSize, minOverhead));
    }
    if (!allowExternalMetaChunk && maxInlineMetaChunkSize > kInlineValueMaxSize) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("max_inline_meta_chunk_size ({}) exceeds SSD inline chunk limit {}; pass "
                                   "--allow_external_meta_chunk to allow external MetaChunks up to {}",
                                   maxInlineMetaChunkSize,
                                   kInlineValueMaxSize,
                                   keyRecordBudget));
    }
    if (maxInlineMetaChunkSize > keyRecordBudget) {
      return makeError(StatusCode::kInvalidArg,
                       fmt::format("max_inline_meta_chunk_size ({}) exceeds key_max_meta_chunk_size ({})",
                                   maxInlineMetaChunkSize,
                                   keyRecordBudget));
    }
    record.features.add(TableFeatures::kInlineValues);
  }
  record.maxInlineMetaChunkSize = maxInlineMetaChunkSize;
  RETURN_ON_ERROR(validateTableRecord(record));
  return record;
}

Result<TableRecord> prepareTableMaxKeyLenIncrease(TableRecord record, Uuid expectedId, uint32_t maxKeyLen) {
  RETURN_ON_ERROR(validateTableRecord(record));
  if (record.id != expectedId) {
    return makeError(StatusCode::kInvalidArg, "Table UUID changed; refusing to update Catalog record");
  }
  if (!isActive(record)) {
    return makeError(StatusCode::kInvalidArg, "Table is archived or deleted");
  }
  if (maxKeyLen < kMaxKeyLen || maxKeyLen > kMaxConfigurableKeyLen) {
    return makeError(
        StatusCode::kInvalidArg,
        fmt::format("max_key_len ({}) must be in [{}, {}]", maxKeyLen, kMaxKeyLen, kMaxConfigurableKeyLen));
  }
  const uint32_t currentLen = effectiveMaxKeyLen(record);
  if (maxKeyLen < currentLen) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("max_key_len cannot be decreased ({} -> {})", currentLen, maxKeyLen));
  }
  if (maxKeyLen > kMaxKeyLen) {
    record.maxKeyLen = maxKeyLen;
    record.features.add(TableFeatures::kLongKeys);
  }
  RETURN_ON_ERROR(validateTableRecord(record));
  return record;
}

template <typename ChangeFn>
CoTryTask<TableRecord> TableCatalog::updateRecord(std::string_view name,
                                                  Uuid expectedId,
                                                  TableEventKind eventKind,
                                                  ChangeFn &&change,
                                                  const flat::UserInfo &user,
                                                  Deadline deadline) {
  auto key = tableCatalogKey(name);
  CO_RETURN_ON_ERROR(key);
  auto reads = co_await store_.batchRead(kCatalogTableRouting, {&*key, 1}, user, deadline);
  CO_RETURN_ON_ERROR(reads);
  auto record = decodeRead(reads->front(), name);
  CO_RETURN_ON_ERROR(record);
  CO_RETURN_ON_ERROR(record->features.checkReadable(record->name));
  if (record->id != expectedId) {
    co_return makeError(StatusCode::kInvalidArg, "Table UUID changed; refusing to update Catalog record");
  }
  auto update = change(*record);
  CO_RETURN_ON_ERROR(update);
  if (!update->changed) {
    co_return std::move(*record);
  }
  const auto &etag = reads->front().etag;
  if (etag.empty()) {
    co_return makeError(StatusCode::kDataCorruption, "Catalog record has no ETag for conditional update");
  }
  auto bytes = encodeTableRecord(*record);
  CO_RETURN_ON_ERROR(bytes);
  KeyStore::WriteOp op{.chunkId = std::move(*key),
                       .data = {reinterpret_cast<const uint8_t *>(bytes->data()), bytes->size()},
                       .expectedTag = etag};
  CO_RETURN_ON_ERROR(co_await store_.batchWrite(kCatalogTableRouting, {&op, 1}, user, deadline));
  if (!op.result) {
    co_return makeError(op.result);
  }
  co_await events_.append(eventKind, record->id, record->name, user, std::move(update->eventDetail), deadline);
  co_return std::move(*record);
}

CoTryTask<void> TableCatalog::create(const TableRecord &record, const flat::UserInfo &user, Deadline deadline) {
  auto key = tableCatalogKey(record.name);
  CO_RETURN_ON_ERROR(key);
  auto bytes = encodeTableRecord(record);
  CO_RETURN_ON_ERROR(bytes);
  // Start the journal before the table is visible, so no write precedes it. Without it the table's counts come from
  // scans only; a creation failing other than on a taken name leaves an unused record under its fresh UUID.
  const auto createdAtUs = static_cast<int64_t>(record.createdAtUs);
  const auto stats = serde::serialize(
      TableStatsRecord{.startedAtUs = createdAtUs,
                       .completedAtUs = createdAtUs,
                       .stats = {},
                       .journal = TableStatsJournal{.startedAtUs = createdAtUs, .lastMergedAtUs = createdAtUs}});
  KeyStore::WriteOp journal{.chunkId = tableStatsKey(record.id),
                            .data = {reinterpret_cast<const uint8_t *>(stats.data()), stats.size()},
                            .failIfExists = true};
  auto started = co_await store_.batchWrite(kCatalogTableRouting, {&journal, 1}, user, deadline);
  const auto &status = started ? journal.result : started.error();
  XLOGF_IF(WARN, !status, "Table {} starts without a stats journal: {}", record.id, status);
  KeyStore::WriteOp op{.chunkId = std::move(*key),
                       .data = {reinterpret_cast<const uint8_t *>(bytes->data()), bytes->size()},
                       .failIfExists = true};
  CO_RETURN_ON_ERROR(co_await store_.batchWrite(kCatalogTableRouting, {&op, 1}, user, deadline));
  if (op.result.code() == StorageClientCode::kChunkAlreadyExists && status) {
    KeyStore::RemoveOp unused{.chunkId = std::move(journal.chunkId),
                              .expectedTag = std::move(journal.resultEtag),
                              .result = Status::OK};
    auto removed = co_await store_.batchRemove(kCatalogTableRouting, {&unused, 1}, user, deadline);
    const auto &removal = removed ? unused.result : removed.error();
    XLOGF_IF(WARN, !removal, "Failed to remove statistics for unused table {}: {}", record.id, removal);
  }
  if (!op.result) {
    co_return makeError(op.result);
  }
  auto createDetail = fmt::format("key={}@{} chunk={}@{} max_value_size={}",
                                  record.keyChainTableId,
                                  record.keyChainTableVersion,
                                  record.chunkChainTableId,
                                  record.chunkChainTableVersion,
                                  Size(record.maxValueSize));
  if (record.maxInlineMetaChunkSize > 0) {
    createDetail += fmt::format(" max_inline_meta_chunk_size={}", record.maxInlineMetaChunkSize);
  }
  if (record.maxKeyLen > 0) {
    createDetail += fmt::format(" max_key_len={}", record.maxKeyLen);
  }
  co_await events_.append(TableEventKind::kCreate, record.id, record.name, user, std::move(createDetail), deadline);
  co_return Void{};
}

CoTryTask<TableRecord> TableCatalog::open(std::string_view name, const flat::UserInfo &user, Deadline deadline) {
  auto key = tableCatalogKey(name);
  CO_RETURN_ON_ERROR(key);
  auto reads = co_await store_.batchRead(kCatalogTableRouting, {&*key, 1}, user, deadline);
  CO_RETURN_ON_ERROR(reads);
  co_return decodeRead(reads->front(), name);
}

CoTryTask<void> TableCatalog::increaseMaxValueSize(std::string_view name,
                                                   Uuid expectedId,
                                                   uint64_t maxValueSize,
                                                   const flat::UserInfo &user,
                                                   Deadline deadline) {
  const uint32_t budget = store_.tableConfig().key_max_meta_chunk_size();
  auto updated = co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kIncreaseMaxValueSize,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        const uint64_t previousSize = record.maxValueSize;
        auto next = prepareTableMaxValueSizeIncrease(std::move(record), expectedId, maxValueSize, budget);
        RETURN_ON_ERROR(next);
        record = std::move(*next);
        if (previousSize == maxValueSize) {
          return RecordUpdate{.changed = false, .eventDetail = {}};
        }
        return RecordUpdate{.changed = true,
                            .eventDetail = fmt::format("{}->{}", Size(previousSize), Size(maxValueSize))};
      },
      user,
      deadline);
  CO_RETURN_ON_ERROR(updated);
  co_return Void{};
}

CoTryTask<void> TableCatalog::setMaxInlineMetaChunkSize(std::string_view name,
                                                        Uuid expectedId,
                                                        uint32_t maxInlineMetaChunkSize,
                                                        bool allowExternalMetaChunk,
                                                        const flat::UserInfo &user,
                                                        Deadline deadline) {
  const uint32_t budget = store_.tableConfig().key_max_meta_chunk_size();
  auto updated = co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kSetMaxInlineMetaChunkSize,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        const uint32_t previousSize = record.maxInlineMetaChunkSize;
        const bool hadInlineFeature = record.features.has(TableFeatures::kInlineValues);
        auto next = prepareTableMaxInlineMetaChunkSize(std::move(record),
                                                       expectedId,
                                                       maxInlineMetaChunkSize,
                                                       budget,
                                                       allowExternalMetaChunk);
        RETURN_ON_ERROR(next);
        record = std::move(*next);
        if (previousSize == maxInlineMetaChunkSize &&
            hadInlineFeature == record.features.has(TableFeatures::kInlineValues)) {
          return RecordUpdate{.changed = false, .eventDetail = {}};
        }
        return RecordUpdate{.changed = true,
                            .eventDetail = fmt::format("{}->{}", previousSize, maxInlineMetaChunkSize)};
      },
      user,
      deadline);
  CO_RETURN_ON_ERROR(updated);
  co_return Void{};
}

CoTryTask<void> TableCatalog::increaseMaxKeyLen(std::string_view name,
                                                Uuid expectedId,
                                                uint32_t maxKeyLen,
                                                const flat::UserInfo &user,
                                                Deadline deadline) {
  auto updated = co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kIncreaseMaxKeyLen,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        const uint32_t previousLen = effectiveMaxKeyLen(record);
        auto next = prepareTableMaxKeyLenIncrease(std::move(record), expectedId, maxKeyLen);
        RETURN_ON_ERROR(next);
        record = std::move(*next);
        if (previousLen == maxKeyLen) {
          return RecordUpdate{.changed = false, .eventDetail = {}};
        }
        return RecordUpdate{.changed = true, .eventDetail = fmt::format("{}->{}", previousLen, maxKeyLen)};
      },
      user,
      deadline);
  CO_RETURN_ON_ERROR(updated);
  co_return Void{};
}

CoTryTask<TableStatsRecord> TableCatalog::readStats(Uuid table, const flat::UserInfo &user, Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  const auto key = tableStatsKey(table);
  auto reads = co_await store_.batchRead(kCatalogTableRouting, {&key, 1}, user, deadline);
  CO_RETURN_ON_ERROR(reads);
  co_return decodeStats(reads->front());
}

CoTryTask<void> TableCatalog::updateStats(Uuid table,
                                          const TableStatsRecord &record,
                                          const flat::UserInfo &user,
                                          Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  KeyStore::WriteOp op{.chunkId = tableStatsKey(table), .data = {}};
  constexpr size_t kMaxAttempts = 3;
  for (size_t attempt = 0;; ++attempt) {
    auto reads = co_await store_.batchRead(kCatalogTableRouting, {&op.chunkId, 1}, user, deadline);
    CO_RETURN_ON_ERROR(reads);
    auto &read = reads->front();
    auto previous = decodeStats(read);
    auto stored = record;
    if (previous) {
      if (record.startedAtUs <= previous->startedAtUs) co_return Void{};
      // A scan replaces the counts; an existing journal goes on from them. Only a table without one takes the
      // record's journal.
      if (previous->journal) stored.journal = previous->journal;
    } else if (read.found) {
      // Statistics are replaceable observations; preserve CAS when repairing them.
      XLOGF(WARN, "Replacing unreadable statistics for table {}: {}", table, previous.error());
    } else if (previous.error().code() != StorageClientCode::kChunkNotFound) {
      co_return makeError(std::move(previous.error()));
    }
    const auto bytes = serde::serialize(stored);
    op.data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()};
    op.expectedTag = std::move(read.etag);
    op.failIfExists = !read.found;
    CO_RETURN_ON_ERROR(co_await store_.batchWrite(kCatalogTableRouting, {&op, 1}, user, deadline));
    if (op.result) {
      recordTableStats(table, stored);
      co_return Void{};
    }
    if (attempt + 1 == kMaxAttempts || !KeyStore::isWriteConflict(op.result)) co_return makeError(std::move(op.result));
  }
}

CoTryTask<void> TableCatalog::mergeStats(Uuid table,
                                         const TableFeatures &features,
                                         const TableStatsDelta &delta,
                                         const flat::UserInfo &user,
                                         Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  // Tables with incompat:inline_values track only HDD counts via the journal (inline puts emit no Allocation while
  // HDD->Inline overwrites emit RemoveRef); full-table liveKeys/logicalBytes are calibrated periodically by Stats.
  TableStatsDelta effective = delta;
  if (features.has(TableFeatures::kInlineValues)) {
    effective.liveKeys = 0;
    effective.logicalBytes = 0;
  }
  if (effective.empty()) {
    co_return Void{};
  }
  // Lost changes or a scan racing the merge make counts drift, not overflow: clamp at zero and leave it to scans.
  // A RemoveRef consumed before its value's Allocation is clamped near zero and runs high (README §Table statistics).
  const auto apply = [](uint64_t &count, int64_t change) {
    const uint64_t magnitude = change >= 0 ? uint64_t(change) : uint64_t(-(change + 1)) + 1;
    if (change >= 0)
      count = count > UINT64_MAX - magnitude ? UINT64_MAX : count + magnitude;
    else
      count = count < magnitude ? 0 : count - magnitude;
  };
  KeyStore::WriteOp op{.chunkId = tableStatsKey(table), .data = {}};
  constexpr size_t kMaxAttempts = 3;
  for (size_t attempt = 0;; ++attempt) {
    auto reads = co_await store_.batchRead(kCatalogTableRouting, {&op.chunkId, 1}, user, deadline);
    CO_RETURN_ON_ERROR(reads);
    auto &read = reads->front();
    if (!read.found && read.status.code() == StorageClientCode::kChunkNotFound) co_return Void{};
    auto record = decodeStats(read);
    CO_RETURN_ON_ERROR(record);
    if (!record->journal) co_return Void{};  // Scans alone count this table.
    apply(record->stats.liveKeys, effective.liveKeys);
    apply(record->stats.logicalBytes, effective.logicalBytes);
    apply(record->stats.hddBlobs, effective.hddBlobs);
    apply(record->stats.hddCapacityBytes, effective.hddCapacityBytes);
    record->journal->lastMergedAtUs = UtcTime::now().toMicroseconds();
    const auto bytes = serde::serialize(*record);
    op.data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()};
    op.expectedTag = std::move(read.etag);
    CO_RETURN_ON_ERROR(co_await store_.batchWrite(kCatalogTableRouting, {&op, 1}, user, deadline));
    if (op.result) {
      recordTableStats(table, *record);
      co_return Void{};
    }
    if (attempt + 1 == kMaxAttempts || !KeyStore::isWriteConflict(op.result)) co_return makeError(std::move(op.result));
  }
}

CoTryTask<void> TableCatalog::remove(std::string_view name,
                                     Uuid expectedId,
                                     const flat::UserInfo &user,
                                     Deadline deadline) {
  return removeImpl(name, expectedId, false, {}, user, deadline);
}

CoTryTask<void> TableCatalog::removePurged(std::string_view name,
                                           Uuid expectedId,
                                           PurgeSummary summary,
                                           const flat::UserInfo &user,
                                           Deadline deadline) {
  return removeImpl(
      name,
      expectedId,
      true,
      fmt::format("hdd_blobs_removed={} ssd_records_removed={}", summary.hddBlobsRemoved, summary.ssdRecordsRemoved),
      user,
      deadline);
}

CoTryTask<void> TableCatalog::removeImpl(std::string_view name,
                                         Uuid expectedId,
                                         bool requirePurged,
                                         std::string detail,
                                         const flat::UserInfo &user,
                                         Deadline deadline) {
  auto key = tableCatalogKey(name);
  CO_RETURN_ON_ERROR(key);
  auto reads = co_await store_.batchRead(kCatalogTableRouting, {&*key, 1}, user, deadline);
  CO_RETURN_ON_ERROR(reads);
  auto record = decodeRead(reads->front(), name);
  CO_RETURN_ON_ERROR(record);
  CO_RETURN_ON_ERROR(record->features.checkReadable(record->name));
  if (record->id != expectedId) {
    co_return makeError(StatusCode::kInvalidArg, "Table UUID changed; refusing to remove Catalog record");
  }
  if (requirePurged && record->lifecycle.state != TableState::kPurged) {
    co_return makeError(StatusCode::kInvalidArg, "Table is not marked purged; refusing to remove Catalog record");
  }
  KeyStore::RemoveOp op{.chunkId = std::move(*key), .expectedTag = reads->front().etag, .result = Status::OK};
  CO_RETURN_ON_ERROR(co_await store_.batchRemove(kCatalogTableRouting, {&op, 1}, user, deadline));
  if (!op.result) {
    co_return makeError(op.result);
  }
  co_await events_.append(TableEventKind::kRemove, expectedId, name, user, std::move(detail), deadline);
  std::array<KeyStore::RemoveOp, 2> records{
      KeyStore::RemoveOp{.chunkId = tableStatsKey(expectedId), .result = Status::OK},
      KeyStore::RemoveOp{.chunkId = tableKey(CatalogKeyKind::TableLeakSweep, expectedId), .result = Status::OK}};
  auto removed = co_await store_.batchRemove(kCatalogTableRouting, records, user, deadline);
  for (const auto &removal : records) {
    const auto &status = removed ? removal.result : removed.error();
    XLOGF_IF(WARN, !status, "Failed to remove {} of table {}: {}", removal.chunkId, expectedId, status);
  }
  co_return Void{};
}

CoTryTask<TableRecord> TableCatalog::archive(std::string_view name,
                                             Uuid expectedId,
                                             const flat::UserInfo &user,
                                             Deadline deadline) {
  const auto now = nowUs();
  co_return co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kArchive,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        if (!isActive(record)) {
          return makeError(StatusCode::kInvalidArg, "Only an active table can be archived");
        }
        record.lifecycle = {.state = TableState::kArchived, .sinceUs = now};
        return RecordUpdate{.changed = true, .eventDetail = {}};
      },
      user,
      deadline);
}

CoTryTask<TableRecord> TableCatalog::unarchive(std::string_view name,
                                               Uuid expectedId,
                                               const flat::UserInfo &user,
                                               Deadline deadline) {
  co_return co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kUnarchive,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        if (record.lifecycle.state != TableState::kArchived) {
          return makeError(StatusCode::kInvalidArg, "Table is not archived");
        }
        record.lifecycle = {};
        return RecordUpdate{.changed = true, .eventDetail = {}};
      },
      user,
      deadline);
}

CoTryTask<TableRecord> TableCatalog::deleteTable(std::string_view name,
                                                 Uuid expectedId,
                                                 Duration retention,
                                                 const flat::UserInfo &user,
                                                 Deadline deadline) {
  if (retention < minDeleteRetention_ || retention == Duration::zero()) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("Retention must be at least {}", minDeleteRetention_));
  }
  const auto now = nowUs();
  co_return co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kDelete,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        if (!isActive(record) && record.lifecycle.state != TableState::kArchived) {
          return makeError(StatusCode::kInvalidArg, "Table is already deleted");
        }
        const uint64_t expireAtUs = now + static_cast<uint64_t>(retention.asUs().count());
        record.lifecycle = {.state = TableState::kDeleted, .sinceUs = now, .expireAtUs = expireAtUs};
        return RecordUpdate{.changed = true,
                            .eventDetail = fmt::format("retention={} purge_after={}",
                                                       retention,
                                                       UtcTime::fromMicroseconds(static_cast<int64_t>(expireAtUs)))};
      },
      user,
      deadline);
}

CoTryTask<TableRecord> TableCatalog::undelete(std::string_view name,
                                              Uuid expectedId,
                                              const flat::UserInfo &user,
                                              Deadline deadline) {
  co_return co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kUndelete,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        if (record.lifecycle.state != TableState::kDeleted) {
          return makeError(StatusCode::kInvalidArg,
                           record.lifecycle.state == TableState::kPurged ? "A purged table cannot be undeleted"
                                                                         : "Table is not deleted");
        }
        record.lifecycle = {};
        return RecordUpdate{.changed = true, .eventDetail = {}};
      },
      user,
      deadline);
}

CoTryTask<TableRecord> TableCatalog::markPurged(std::string_view name,
                                                Uuid expectedId,
                                                const flat::UserInfo &user,
                                                Deadline deadline) {
  const auto now = nowUs();
  co_return co_await updateRecord(
      name,
      expectedId,
      TableEventKind::kMarkPurged,
      [&](TableRecord &record) -> Result<RecordUpdate> {
        auto &lifecycle = record.lifecycle;
        if (lifecycle.state == TableState::kPurged) {
          return RecordUpdate{.changed = false, .eventDetail = {}};
        }
        if (lifecycle.state != TableState::kDeleted) {
          return makeError(StatusCode::kInvalidArg, "Table must be deleted before it can be purged");
        }
        if (now < lifecycle.expireAtUs) {
          return makeError(StatusCode::kInvalidArg,
                           fmt::format("Deleted table cannot be purged until {}",
                                       UtcTime::fromMicroseconds(static_cast<int64_t>(lifecycle.expireAtUs))));
        }
        lifecycle = {.state = TableState::kPurged, .sinceUs = now, .expireAtUs = lifecycle.expireAtUs};
        return RecordUpdate{
            .changed = true,
            .eventDetail =
                fmt::format("purge_after={}", UtcTime::fromMicroseconds(static_cast<int64_t>(lifecycle.expireAtUs)))};
      },
      user,
      deadline);
}

CoTryTask<TableCatalog::StoredLeakSweep> TableCatalog::readLeakSweep(Uuid table,
                                                                     const flat::UserInfo &user,
                                                                     Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  const auto key = tableKey(CatalogKeyKind::TableLeakSweep, table);
  auto reads = co_await store_.batchRead(kCatalogTableRouting, {&key, 1}, user, deadline);
  CO_RETURN_ON_ERROR(reads);
  auto &read = reads->front();
  if (!read.found) {
    if (read.status.code() == StorageClientCode::kChunkNotFound) co_return StoredLeakSweep{};
    co_return makeError(std::move(read.status));
  }
  TableLeakSweepRecord record;
  auto decoded =
      serde::deserialize(record, std::string_view(reinterpret_cast<const char *>(read.data.data()), read.data.size()));
  if (!decoded) {
    // Progress is replaceable: start a new sweep and replace the record by CAS, like unreadable statistics.
    XLOGF(WARN, "Replacing unreadable leak sweep progress of table {}: {}", table, decoded.error());
    co_return StoredLeakSweep{.etag = std::move(read.etag)};
  }
  co_return StoredLeakSweep{.record = std::move(record), .etag = std::move(read.etag)};
}

CoTryTask<storage::ETag> TableCatalog::writeLeakSweep(Uuid table,
                                                      const TableLeakSweepRecord &record,
                                                      const storage::ETag &etag,
                                                      const flat::UserInfo &user,
                                                      Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  const auto bytes = serde::serialize(record);
  KeyStore::WriteOp op{.chunkId = tableKey(CatalogKeyKind::TableLeakSweep, table),
                       .data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()},
                       .expectedTag = etag,
                       .failIfExists = etag.empty()};
  CO_RETURN_ON_ERROR(co_await store_.batchWrite(kCatalogTableRouting, {&op, 1}, user, deadline));
  if (!op.result) co_return makeError(std::move(op.result));
  co_return std::move(op.resultEtag);
}

CoTryTask<TableCatalogPage> TableCatalog::list(std::string_view cursor,
                                               uint32_t limit,
                                               uint32_t concurrency,
                                               const flat::UserInfo &user,
                                               Deadline deadline,
                                               const CorruptEntryCallback &onCorrupt) {
  if (limit == 0 || limit > kMaxCatalogPageSize || concurrency == 0 || cursor.size() > kInlineValueMaxSize) {
    co_return makeError(StatusCode::kInvalidArg, "Invalid catalog page limit or cursor size");
  }
  Cursor position;
  if (!cursor.empty()) {
    CO_RETURN_ON_ERROR(serde::deserialize(position, cursor));
    if (position.chainIndex >= store_.chains().size()) {
      co_return makeError(StatusCode::kInvalidArg, "Catalog cursor chain index out of range");
    }
  }
  const auto [begin, end] = tableCatalogRange();
  TableCatalogPage page;
  while (position.chainIndex < store_.chains().size() && page.tables.size() < limit) {
    const auto resumeEnd = position.end.empty() ? end : ChunkId(position.end);
    if (resumeEnd <= begin || resumeEnd > end) {
      co_return makeError(StatusCode::kInvalidArg, "Catalog cursor outside table range");
    }
    const auto remaining = limit - page.tables.size();
    // Prefetch across chains only when not continuing an unfinished chain.
    const auto count = position.end.empty()
                           ? std::min<size_t>({concurrency, remaining, store_.chains().size() - position.chainIndex})
                           : 1;
    std::vector<KeyStore::ListOp> ops;
    ops.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      ops.push_back({.chainId = store_.chains()[position.chainIndex + i],
                     .chunkIdBegin = begin,
                     .chunkIdEnd = i == 0 ? resumeEnd : end,
                     .maxResults = static_cast<uint32_t>(remaining / count)});
    }
    CO_RETURN_ON_ERROR(co_await store_.listChunks(ops, user, deadline));
    for (const auto &op : ops) {
      if (!op.status) co_return makeError(op.status);
    }
    // Keep one cursor; finish the first incomplete chain before advancing.
    std::vector<ChunkId> keys;
    for (auto &op : ops) {
      if (op.moreChunksInRange) position.end = op.results.back().chunkId.data();
      for (auto &entry : op.results) {
        keys.push_back(std::move(entry.chunkId));
      }
      if (op.moreChunksInRange) break;
      ++position.chainIndex.value;
      position.end.clear();
    }
    auto reads = co_await store_.batchRead(kCatalogTableRouting, keys, user, deadline);
    CO_RETURN_ON_ERROR(reads);
    for (size_t i = 0; i < reads->size(); ++i) {
      auto &read = (*reads)[i];
      if (!read.found && read.status.code() == StorageClientCode::kChunkNotFound) continue;
      auto name = parseTableCatalogKey(keys[i]);
      if (!name) {
        if (onCorrupt) {
          onCorrupt(keys[i], name.error());
          continue;
        }
        co_return makeError(std::move(name.error()));
      }
      auto record = decodeRead(read, *name);
      if (!record) {
        if (onCorrupt && record.error().code() == StatusCode::kDataCorruption) {
          onCorrupt(keys[i], record.error());
          continue;
        }
        co_return makeError(std::move(record.error()));
      }
      page.tables.push_back(std::move(*record));
    }
  }
  if (position.chainIndex < store_.chains().size()) page.next = serde::serialize(position);
  co_return page;
}

}  // namespace hf3fs::blob_kv
