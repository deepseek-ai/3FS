#include <gtest/gtest.h>

#include "client/blob_kv/TableCatalog.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvTableCatalog, StatsAcceptHistoricalBytes) {
  // Historical TableStats: framed body with eight fixed-width uint64 fields, before Candidate counts.
  const std::string historical =
      std::string("\x40\x01", 2) + std::string(7, '\0') + std::string("\x02", 1) + std::string(55, '\0');
  TableStats stats;
  ASSERT_TRUE(serde::deserialize(stats, historical));
  EXPECT_EQ(stats.metaBytes, 1);
  EXPECT_EQ(stats.liveKeys, 2);
  EXPECT_EQ(stats.candidateRecords, 0);
  EXPECT_EQ(stats.candidateBytes, 0);
  stats.candidateRecords = 3;
  stats.candidateBytes = 100;
  TableStats decoded;
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(stats)));
  EXPECT_EQ(decoded.candidateRecords, 3);
  EXPECT_EQ(decoded.candidateBytes, 100);
}

TEST(BlobKvTableCatalog, RecordRoundTripAndValidation) {
  TableRecord record;
  record.id = Uuid::from(1, 2);
  record.name = "a-table-name-longer-than-16";
  record.keyCluster = "key-cluster";
  record.chunkCluster = "chunk-cluster";
  record.keyChainTableId = Varint32(11);
  record.keyChainTableVersion = Varint32(1);
  record.chunkChainTableId = Varint32(2);
  record.chunkChainTableVersion = Varint32(1);
  record.keyChainMapper = "hash_v1";
  record.chunkChainMapper = "hash_v1";
  record.chunkSize = 16 << 20;
  record.footerReserved = 128 << 10;
  record.maxValueSize = 256 << 20;
  record.createdAtUs = 1;

  auto encoded = encodeTableRecord(record);
  ASSERT_TRUE(encoded);
  auto decoded = decodeTableRecord(*encoded);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(serde::serialize(*decoded), *encoded);
  EXPECT_EQ(decoded->id, record.id);
  EXPECT_EQ(decoded->name, record.name);
  constexpr uint32_t kKeyRecordBudget = 64 << 10;
  for (const uint64_t limit : {uint64_t(256_MB), uint64_t(1_GB), uint64_t(2_GB), uint64_t(32_GB)}) {
    auto increased = prepareTableMaxValueSizeIncrease(record, record.id, limit, kKeyRecordBudget);
    ASSERT_TRUE(increased);
    EXPECT_EQ(increased->maxValueSize, limit);
    increased->maxValueSize = record.maxValueSize;
    EXPECT_EQ(serde::serialize(*increased), *encoded);
  }
  for (const uint64_t limit : {uint64_t(0), uint64_t(128_MB), uint64_t(64_GB), UINT64_MAX}) {
    EXPECT_FALSE(prepareTableMaxValueSizeIncrease(record, record.id, limit, kKeyRecordBudget));
  }
  // KeyRecords may exceed the inline threshold; the KeyStore value budget sets the location limit.
  EXPECT_TRUE(prepareTableMaxValueSizeIncrease(record, record.id, 2_GB, kInlineValueMaxSize));
  EXPECT_FALSE(prepareTableMaxValueSizeIncrease(record, record.id, 32_GB, kInlineValueMaxSize));
  EXPECT_FALSE(prepareTableMaxValueSizeIncrease(record, Uuid::random(), 1_GB, kKeyRecordBudget));
  EXPECT_FALSE(prepareTableMaxValueSizeIncrease(TableRecord{}, record.id, 1_GB, kKeyRecordBudget));
  EXPECT_FALSE(decodeTableRecord(std::string_view(*encoded).substr(0, encoded->size() - 1)));
  EXPECT_FALSE(decodeTableRecord(std::string(kInlineValueMaxSize + 1, '\0')));
  EXPECT_FALSE(decodeTableRecord(serde::serialize(TableRecord{})));

  record.keyCluster.assign(kInlineValueMaxSize, 'x');
  EXPECT_FALSE(encodeTableRecord(record));
  record.keyCluster = "key-cluster";
  record.footerReserved = record.chunkSize;
  EXPECT_FALSE(encodeTableRecord(record));
  record.footerReserved = 128 << 10;
  record.id = Uuid::zero();
  EXPECT_FALSE(encodeTableRecord(record));
}

// TableRecord as binaries that predate table lifecycles encode and decode it.
struct LegacyTableRecord {
  SERDE_STRUCT_FIELD(id, Uuid::zero());
  SERDE_STRUCT_FIELD(name, std::string{});
  SERDE_STRUCT_FIELD(keyCluster, std::string{});
  SERDE_STRUCT_FIELD(chunkCluster, std::string{});
  SERDE_STRUCT_FIELD(keyChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(keyChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(keyChainMapper, std::string{});
  SERDE_STRUCT_FIELD(chunkChainMapper, std::string{});
  SERDE_STRUCT_FIELD(chunkSize, uint64_t{});
  SERDE_STRUCT_FIELD(footerReserved, uint64_t{});
  SERDE_STRUCT_FIELD(maxValueSize, uint64_t{});
  SERDE_STRUCT_FIELD(createdAtUs, uint64_t{});
};

TEST(BlobKvTableCatalog, LifecycleCompatibility) {
  LegacyTableRecord legacy;
  legacy.id = Uuid::from(1, 2);
  legacy.name = "table";
  legacy.keyCluster = legacy.chunkCluster = "cluster";
  legacy.keyChainTableId = legacy.keyChainTableVersion = Varint32(1);
  legacy.chunkChainTableId = legacy.chunkChainTableVersion = Varint32(2);
  legacy.keyChainMapper = legacy.chunkChainMapper = "hash_v1";
  legacy.chunkSize = 16 << 20;
  legacy.footerReserved = 128 << 10;
  legacy.maxValueSize = 256 << 20;
  legacy.createdAtUs = 1;

  // Records of older binaries are active; older binaries read a deleted record as an active one.
  auto record = decodeTableRecord(serde::serialize(legacy));
  ASSERT_TRUE(record) << record.error().describe();
  EXPECT_TRUE(isActive(*record));
  record->lifecycle = TableLifecycle{.state = TableState::kDeleted, .sinceUs = 10, .expireAtUs = 20};
  auto encoded = encodeTableRecord(*record);
  ASSERT_TRUE(encoded) << encoded.error().describe();
  LegacyTableRecord read;
  ASSERT_TRUE(serde::deserialize(read, *encoded));
  EXPECT_EQ(read.id, legacy.id);
  EXPECT_EQ(read.createdAtUs, legacy.createdAtUs);
  auto decoded = decodeTableRecord(*encoded);
  ASSERT_TRUE(decoded) << decoded.error().describe();
  ASSERT_FALSE(isActive(*decoded));
  EXPECT_EQ(decoded->lifecycle.state, TableState::kDeleted);
  EXPECT_EQ(decoded->lifecycle.expireAtUs, 20);

  // A lifecycle needs its times, and a lifecycle table keeps its value limit.
  EXPECT_FALSE(prepareTableMaxValueSizeIncrease(*record, record->id, 1_GB, 64 << 10));
  record->lifecycle = TableLifecycle{.state = TableState::kPurged, .sinceUs = 30, .expireAtUs = 20};
  EXPECT_TRUE(encodeTableRecord(*record));  // Purged at 30, after it expired.
  record->lifecycle.sinceUs = 19;
  EXPECT_FALSE(encodeTableRecord(*record));
  record->lifecycle = TableLifecycle{.state = TableState::kDeleted, .sinceUs = 10, .expireAtUs = 9};
  EXPECT_FALSE(encodeTableRecord(*record));
  record->lifecycle = TableLifecycle{.state = TableState::kArchived};
  EXPECT_FALSE(encodeTableRecord(*record));
  record->lifecycle = TableLifecycle{.state = TableState::kActive, .sinceUs = 1};
  EXPECT_FALSE(encodeTableRecord(*record));
  record->lifecycle = TableLifecycle{.state = TableState::kArchived, .sinceUs = 1};
  EXPECT_TRUE(encodeTableRecord(*record));
  record->lifecycle.state = static_cast<TableState>(9);
  EXPECT_FALSE(encodeTableRecord(*record));

  static_assert(tableStateName(TableState::kActive) == "active");
  static_assert(tableStateName(TableState::kArchived) == "archived");
  static_assert(tableStateName(TableState::kDeleted) == "deleted");
  static_assert(tableStateName(TableState::kPurged) == "purged");
  static_assert(tableStateName(static_cast<TableState>(9)) == "unknown");
}

TEST(BlobKvTableCatalog, CatalogKeys) {
  const auto [begin, end] = tableCatalogRange();
  for (const auto &name : {std::string("test1"), std::string("team:table"), std::string(kMaxTableNameBytes, 'x')}) {
    auto key = tableCatalogKey(name);
    ASSERT_TRUE(key);
    EXPECT_EQ(key->data(), std::string("\x22\x01") + name + '\0');
    EXPECT_GE(*key, begin);
    EXPECT_LT(*key, end);
    auto parsed = parseTableCatalogKey(*key);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(*parsed, name);
  }
  EXPECT_FALSE(tableCatalogKey(""));
  EXPECT_FALSE(tableCatalogKey(std::string(kMaxTableNameBytes + 1, 'x')));
  EXPECT_FALSE(tableCatalogKey(std::string("a\0b", 3)));
  EXPECT_FALSE(parseTableCatalogKey(begin));
  EXPECT_FALSE(parseTableCatalogKey(ChunkId(std::string("\x22\x01test1"))));
  EXPECT_FALSE(parseTableCatalogKey(ChunkId(std::string("\x22\x02test1"))));
  EXPECT_LT(end, ChunkId(std::string("\x22\x02test1")));
  EXPECT_FALSE(parseTableCatalogKey(ChunkId(std::string("\x20test1"))));
}

TEST(BlobKvTableCatalog, FixedTableIdentity) {
  const auto id = Uuid::from(1, 2);
  const auto table = id;
  ASSERT_TRUE(validateTableId(table));
  static_assert(sizeof(table) == 16);
  EXPECT_FALSE(validateTableId(Uuid::zero()));
  EXPECT_FALSE(decodeTableId(table.asStringView().substr(1)));
  EXPECT_FALSE(decodeTableId(table.asString() + "x"));
  EXPECT_FALSE(decodeTableId("test1"));
  EXPECT_FALSE(decodeTableId(Uuid::zero().asStringView()));

  const auto meta = makeMetaChunkId(table, "key");
  EXPECT_EQ(meta.data(), std::string("\x20") + table.asString() + std::string("\x03\x00key", 5));
  const auto [parsedTable, parsedKey] = parseMetaChunkId(meta);
  EXPECT_EQ(parsedTable, table);
  EXPECT_EQ(parsedKey, "key");
  const auto pending = makePendingChunkId(table, id);
  const auto blob = makeBlobId(table, id);
  EXPECT_EQ(pending.data(), std::string("\x21") + table.asString() + id.asString());
  EXPECT_EQ(blob.data(), std::string("\x00\x02", 2) + table.asString() + id.asString());
  auto parsedBlob = parseBlobKvBlobId(blob);
  ASSERT_TRUE(parsedBlob);
  EXPECT_EQ(parsedBlob->table, table);
  EXPECT_EQ(parsedBlob->uuid, id);

  const std::pair<ChunkId, std::pair<ChunkId, ChunkId>> ranges[] = {
      {meta, metaChunkRangeForTable(table)},
      {pending, pendingChunkRangeForTable(table)},
      {blob, blobIdRangeForTable(table)},
  };
  for (const auto &[key, range] : ranges) {
    EXPECT_GE(key, range.first);
    EXPECT_LT(key, range.second);
  }
}

TEST(BlobKvTableCatalog, TableEventKeysAndRecords) {
  const auto [eventBegin, eventEnd] = TableEventLog::keyRange();
  const auto [tableBegin, tableEnd] = tableCatalogRange();
  EXPECT_LE(tableEnd, eventBegin);
  EXPECT_LT(ChunkId(std::string("\x22\x03\xff", 3)), eventBegin);

  UuidV7Generator gen;
  const Uuid id1 = gen.next(UtcTime::fromMicroseconds(100));
  const Uuid id2 = gen.next(UtcTime::fromMicroseconds(100));
  const Uuid id3 = gen.next(UtcTime::fromMicroseconds(256));
  const auto k1 = TableEventLog::makeKey(id1);
  const auto k2 = TableEventLog::makeKey(id2);
  const auto k3 = TableEventLog::makeKey(id3);
  ASSERT_TRUE(k1);
  ASSERT_TRUE(k2);
  ASSERT_TRUE(k3);
  EXPECT_EQ(k1->data().size(), 18u);
  EXPECT_GE(*k1, eventBegin);
  EXPECT_LT(*k3, eventEnd);
  EXPECT_LT(*k1, *k2);
  EXPECT_LT(*k2, *k3);

  // Non-v7 UUIDs are rejected by `makeKey`.
  EXPECT_FALSE(TableEventLog::makeKey(Uuid::zero()));
  EXPECT_FALSE(TableEventLog::makeKey(Uuid::random()));

  auto parsed = TableEventLog::parseKey(*k2);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(*parsed, id2);
  EXPECT_FALSE(TableEventLog::parseKey(eventBegin));
  EXPECT_FALSE(TableEventLog::parseKey(ChunkId(std::string("\x22\x01", 2) + id1.asString())));
  EXPECT_FALSE(TableEventLog::parseKey(ChunkId(std::string("\x22\x04", 2) + Uuid::random().asString())));
  EXPECT_FALSE(TableEventLog::parseKey(ChunkId(std::string("\x22\x04", 2) + std::string(16, '\0'))));

  EXPECT_TRUE(TableEventLog::isSingleLineText(""));
  EXPECT_TRUE(TableEventLog::isSingleLineText("host-01:12345"));
  EXPECT_FALSE(TableEventLog::isSingleLineText(std::string("bad\0actor", 9)));
  EXPECT_FALSE(TableEventLog::isSingleLineText("bad\tactor"));
  EXPECT_FALSE(TableEventLog::isSingleLineText("bad\ractor"));
  EXPECT_FALSE(TableEventLog::isSingleLineText("bad\nactor"));

  TableEventRecord event{.timestampUs = 256,
                         .eventId = id1,
                         .kind = TableEventKind::kDelete,
                         .tableId = Uuid::random(),
                         .tableName = "bench",
                         .uid = 1000,
                         .actor = "host:123",
                         .detail = "retention=7day"};
  auto encoded = event.encode();
  ASSERT_TRUE(encoded) << encoded.error().describe();
  auto decoded = TableEventRecord::decode(*encoded);
  ASSERT_TRUE(decoded) << decoded.error().describe();
  EXPECT_EQ(serde::serialize(*decoded), *encoded);

  event.eventId = Uuid::random();  // v4 is rejected.
  EXPECT_FALSE(event.encode());
  event.eventId = id1;
  event.detail = "bad\nline";
  EXPECT_FALSE(event.encode());
  event.detail = "ok";
  event.kind = static_cast<TableEventKind>(99);
  EXPECT_FALSE(event.encode());
}

TEST(BlobKvTableCatalog, FeaturesCompatibilityAndValidation) {
  // Legacy records (without the features field) decode with all bitmasks 0.
  LegacyTableRecord legacy;
  legacy.id = Uuid::from(3, 4);
  legacy.name = "legacy-table";
  legacy.keyCluster = legacy.chunkCluster = "cluster";
  legacy.keyChainTableId = legacy.keyChainTableVersion = Varint32(1);
  legacy.chunkChainTableId = legacy.chunkChainTableVersion = Varint32(2);
  legacy.keyChainMapper = legacy.chunkChainMapper = "hash_v1";
  legacy.chunkSize = 16 << 20;
  legacy.footerReserved = 128 << 10;
  legacy.maxValueSize = 256 << 20;
  legacy.createdAtUs = 1;

  auto record = decodeTableRecord(serde::serialize(legacy));
  ASSERT_TRUE(record) << record.error().describe();
  EXPECT_TRUE(record->features.empty());
  EXPECT_TRUE(record->features.checkReadable(record->name));
  EXPECT_TRUE(record->features.checkWritable(record->name));

  // Known ro_compat feature round-trips and stays readable by LegacyTableRecord.
  TableFeatures journaled;
  journaled.add(TableFeatures::kJournaledWrites);
  EXPECT_TRUE(journaled.has(TableFeatures::kJournaledWrites));
  TableFeatures expectedSupported = journaled;
  expectedSupported.add(TableFeatures::kInlineValues);
  expectedSupported.add(TableFeatures::kLongKeys);
  EXPECT_EQ(TableFeatures::supported(), expectedSupported);
  EXPECT_EQ(TableFeatures::defaultForNewTable(), journaled);

  record->features |= journaled;
  auto encoded = encodeTableRecord(*record);
  ASSERT_TRUE(encoded) << encoded.error().describe();
  LegacyTableRecord legacyRead;
  ASSERT_TRUE(serde::deserialize(legacyRead, *encoded));
  EXPECT_EQ(legacyRead.id, legacy.id);
  auto decoded = decodeTableRecord(*encoded);
  ASSERT_TRUE(decoded) << decoded.error().describe();
  EXPECT_EQ(decoded->features, journaled);
  EXPECT_TRUE(decoded->features.checkReadable(decoded->name));
  EXPECT_TRUE(decoded->features.checkWritable(decoded->name));

  // Unknown compat bits are ignored on both read and write.
  TableFeatures unknownCompat = decoded->features;
  unknownCompat.compat = uint64_t{1} << 5;
  EXPECT_TRUE(unknownCompat.checkReadable(decoded->name));
  EXPECT_TRUE(unknownCompat.checkWritable(decoded->name));

  // Unknown ro_compat bits allow reading but block writing with kReadOnlyMode.
  TableFeatures unknownRoCompat = decoded->features;
  unknownRoCompat.roCompat |= uint64_t{1} << 7;
  EXPECT_TRUE(unknownRoCompat.checkReadable(decoded->name));
  auto roWrite = unknownRoCompat.checkWritable(decoded->name);
  ASSERT_TRUE(roWrite.hasError());
  EXPECT_EQ(roWrite.error().code(), StatusCode::kReadOnlyMode);

  // Unknown incompat bits block both reading and writing with kNotImplemented.
  TableFeatures unknownIncompat = decoded->features;
  unknownIncompat.incompat = uint64_t{1} << 2;
  auto incompatRead = unknownIncompat.checkReadable(decoded->name);
  ASSERT_TRUE(incompatRead.hasError());
  EXPECT_EQ(incompatRead.error().code(), StatusCode::kNotImplemented);
  auto incompatWrite = unknownIncompat.checkWritable(decoded->name);
  ASSERT_TRUE(incompatWrite.hasError());
  EXPECT_EQ(incompatWrite.error().code(), StatusCode::kNotImplemented);

  // maxInlineMetaChunkSize requires incompat:inline_values and must exceed empty-tags KeyRecord size.
  TableRecord inlineTable = *decoded;
  inlineTable.maxInlineMetaChunkSize = kInlineValueMaxSize;
  EXPECT_FALSE(encodeTableRecord(inlineTable));
  inlineTable.features.add(TableFeatures::kInlineValues);
  EXPECT_TRUE(encodeTableRecord(inlineTable));
  inlineTable.maxInlineMetaChunkSize = keyRecordMaxSerdeSize({}, /*numLocations=*/0);
  EXPECT_FALSE(encodeTableRecord(inlineTable));

  // Formatting (toString and fmt::format) omits zero categories and stays single-line.
  EXPECT_EQ(fmt::format("{}", TableFeatures{}), "none");
  EXPECT_EQ(fmt::format("{}", journaled), "ro_compat:journaled_writes");
  EXPECT_EQ(
      fmt::format("{}",
                  TableFeatures{.compat = 0x2,
                                .roCompat = TableFeatures::kJournaledWrites.bit | 0x4,
                                .incompat = TableFeatures::kInlineValues.bit | TableFeatures::kLongKeys.bit | 0x4}),
      "compat:unknown:0x2 ro_compat:journaled_writes,unknown:0x4 "
      "incompat:inline_values,long_keys,unknown:0x4");
  EXPECT_TRUE(TableEventLog::isSingleLineText(unknownRoCompat.toString()));
}

TEST(BlobKvTableCatalog, PrepareTableMaxInlineMetaChunkSizeAndStatsDelta) {
  TableRecord base;
  base.id = Uuid::random();
  base.name = "inline-cfg";
  base.keyCluster = "ssd";
  base.chunkCluster = "hdd";
  base.keyChainTableId = 1;
  base.keyChainTableVersion = 1;
  base.chunkChainTableId = 2;
  base.chunkChainTableVersion = 1;
  base.keyChainMapper = "hash_v1";
  base.chunkChainMapper = "hash_v1";
  base.chunkSize = 16_MB;
  base.footerReserved = 128_KB;
  base.maxValueSize = 256_MB;
  base.createdAtUs = 1000;
  base.features = TableFeatures::defaultForNewTable();

  constexpr uint32_t kBudget = kMinKeyMaxMetaChunkSize;
  const uint32_t minOverhead = static_cast<uint32_t>(keyRecordMaxSerdeSize({}, /*numLocations=*/0));

  // Enabling 4096 monotonically sets incompat:inline_values.
  auto enabled =
      prepareTableMaxInlineMetaChunkSize(base, base.id, kInlineValueMaxSize, kBudget, /*allowExternalMetaChunk=*/false);
  ASSERT_TRUE(enabled) << enabled.error().describe();
  EXPECT_EQ(enabled->maxInlineMetaChunkSize, kInlineValueMaxSize);
  EXPECT_TRUE(enabled->features.has(TableFeatures::kInlineValues));

  // Disabling (0) keeps incompat:inline_values so older clients still cannot misread existing inline records.
  auto disabled = prepareTableMaxInlineMetaChunkSize(*enabled, base.id, 0, kBudget, /*allowExternalMetaChunk=*/false);
  ASSERT_TRUE(disabled) << disabled.error().describe();
  EXPECT_EQ(disabled->maxInlineMetaChunkSize, 0u);
  EXPECT_TRUE(disabled->features.has(TableFeatures::kInlineValues));

  // Bounds & escape hatch checks.
  EXPECT_FALSE(
      prepareTableMaxInlineMetaChunkSize(base, base.id, minOverhead, kBudget, /*allowExternalMetaChunk=*/false));
  EXPECT_FALSE(prepareTableMaxInlineMetaChunkSize(base,
                                                  base.id,
                                                  kInlineValueMaxSize + 1,
                                                  kBudget,
                                                  /*allowExternalMetaChunk=*/false));
  auto external = prepareTableMaxInlineMetaChunkSize(base,
                                                     base.id,
                                                     8192,
                                                     kBudget,
                                                     /*allowExternalMetaChunk=*/true);
  ASSERT_TRUE(external) << external.error().describe();
  EXPECT_EQ(external->maxInlineMetaChunkSize, 8192u);
  EXPECT_FALSE(
      prepareTableMaxInlineMetaChunkSize(base, base.id, kBudget + 1, kBudget, /*allowExternalMetaChunk=*/true));
  EXPECT_FALSE(
      prepareTableMaxInlineMetaChunkSize(base, Uuid::random(), 4096, kBudget, /*allowExternalMetaChunk=*/false));

  TableRecord archived = base;
  archived.lifecycle = {.state = TableState::kArchived, .sinceUs = 2000, .expireAtUs = 0};
  EXPECT_FALSE(prepareTableMaxInlineMetaChunkSize(archived, base.id, 4096, kBudget, /*allowExternalMetaChunk=*/false));

  // TableEventKind::kSetMaxInlineMetaChunkSize round-trips cleanly.
  EXPECT_EQ(tableEventKindName(TableEventKind::kSetMaxInlineMetaChunkSize), "set_max_inline_meta_chunk_size");

  // TableStats inlineKeys/inlineBytes and TableStatsRecord::sampleEvery serde round-trip.
  TableStatsRecord statsRec{
      .startedAtUs = 100,
      .completedAtUs = 200,
      .stats = {.metaBytes = 10000, .liveKeys = 10, .logicalBytes = 5000, .inlineKeys = 7, .inlineBytes = 2100},
      .sampleEvery = 64,
  };
  TableStatsRecord decodedStats;
  ASSERT_TRUE(serde::deserialize(decodedStats, serde::serialize(statsRec)));
  EXPECT_EQ(decodedStats.stats.inlineKeys, 7u);
  EXPECT_EQ(decodedStats.stats.inlineBytes, 2100u);
  EXPECT_EQ(decodedStats.sampleEvery, 64u);
}

TEST(BlobKvTableCatalog, PrepareTableMaxKeyLenIncreaseAndValidation) {
  TableRecord base;
  base.id = Uuid::random();
  base.name = "long-key-cfg";
  base.keyCluster = "ssd";
  base.chunkCluster = "hdd";
  base.keyChainTableId = 1;
  base.keyChainTableVersion = 1;
  base.chunkChainTableId = 2;
  base.chunkChainTableVersion = 1;
  base.keyChainMapper = "hash_v1";
  base.chunkChainMapper = "hash_v1";
  base.chunkSize = 16_MB;
  base.footerReserved = 128_KB;
  base.maxValueSize = 256_MB;
  base.createdAtUs = 1000;
  base.features = TableFeatures::defaultForNewTable();

  EXPECT_EQ(base.maxKeyLen, 0u);
  EXPECT_EQ(effectiveMaxKeyLen(base), kMaxKeyLen);

  // Keeping default 128 is a no-op and does not add incompat:long_keys.
  auto unchanged = prepareTableMaxKeyLenIncrease(base, base.id, kMaxKeyLen);
  ASSERT_TRUE(unchanged) << unchanged.error().describe();
  EXPECT_EQ(unchanged->maxKeyLen, 0u);
  EXPECT_FALSE(unchanged->features.has(TableFeatures::kLongKeys));

  // Increasing above 128 sets maxKeyLen and monotonically adds incompat:long_keys.
  auto raised = prepareTableMaxKeyLenIncrease(base, base.id, 512);
  ASSERT_TRUE(raised) << raised.error().describe();
  EXPECT_EQ(raised->maxKeyLen, 512u);
  EXPECT_EQ(effectiveMaxKeyLen(*raised), 512u);
  EXPECT_TRUE(raised->features.has(TableFeatures::kLongKeys));

  auto encoded = encodeTableRecord(*raised);
  ASSERT_TRUE(encoded) << encoded.error().describe();
  auto decoded = decodeTableRecord(*encoded);
  ASSERT_TRUE(decoded) << decoded.error().describe();
  EXPECT_EQ(decoded->maxKeyLen, 512u);
  EXPECT_TRUE(decoded->features.has(TableFeatures::kLongKeys));

  // Further increase up to 1024 succeeds; decreasing or exceeding 1024 fails.
  auto maxLen = prepareTableMaxKeyLenIncrease(*raised, base.id, kMaxConfigurableKeyLen);
  ASSERT_TRUE(maxLen) << maxLen.error().describe();
  EXPECT_EQ(maxLen->maxKeyLen, kMaxConfigurableKeyLen);
  EXPECT_FALSE(prepareTableMaxKeyLenIncrease(*maxLen, base.id, 512));
  EXPECT_FALSE(prepareTableMaxKeyLenIncrease(base, base.id, kMaxKeyLen - 1));
  EXPECT_FALSE(prepareTableMaxKeyLenIncrease(base, base.id, kMaxConfigurableKeyLen + 1));
  EXPECT_FALSE(prepareTableMaxKeyLenIncrease(base, Uuid::random(), kMaxConfigurableKeyLen));

  // Direct record validation enforces two-way incompat:long_keys <-> maxKeyLen > 0, canonical bounds, and footer
  // budget.
  TableRecord missingFeature = *maxLen;
  missingFeature.features.incompat = 0;
  EXPECT_FALSE(encodeTableRecord(missingFeature));

  TableRecord strippedField = base;
  strippedField.features.add(TableFeatures::kLongKeys);
  EXPECT_FALSE(encodeTableRecord(strippedField));

  TableRecord nonCanonical = base;
  nonCanonical.maxKeyLen = kMaxKeyLen;
  nonCanonical.features.add(TableFeatures::kLongKeys);
  EXPECT_FALSE(encodeTableRecord(nonCanonical));

  TableRecord tinyFooter = *maxLen;
  tinyFooter.footerReserved = 256;
  EXPECT_FALSE(encodeTableRecord(tinyFooter));

  TableRecord archived = base;
  archived.lifecycle = {.state = TableState::kArchived, .sinceUs = 2000, .expireAtUs = 0};
  EXPECT_FALSE(prepareTableMaxKeyLenIncrease(archived, base.id, kMaxConfigurableKeyLen));

  EXPECT_EQ(tableEventKindName(TableEventKind::kIncreaseMaxKeyLen), "increase_max_key_len");
}

}  // namespace
}  // namespace hf3fs::blob_kv
