#include <functional>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "common/serde/Serde.h"

namespace hf3fs::blob_kv {
namespace {

std::string encodeTableBody(std::string_view body) {
  serde::Out<DownwardBytes<net::Allocator<>>> output;
  const auto start = output.tableBegin(false);
  output.append(body.data(), body.size());
  output.tableEnd(start);
  return output.bytes().toString();
}

std::string replaceFieldBytes(const auto &record, std::string_view name, std::string_view bytes) {
  serde::Out<DownwardBytes<net::Allocator<>>> output;
  const auto start = output.tableBegin(false);
  refl::Helper::iterate<std::decay_t<decltype(record)>, true>([&](auto field) {
    if (field.name == name) {
      output.append(bytes.data(), bytes.size());
    } else {
      serde::serialize(record.*field.getter, output);
    }
  });
  output.tableEnd(start);
  return output.bytes().toString();
}

TEST(BlobKvSerde, KeyRecordRoundTrip) {
  KeyRecord record;
  record.locations.push_back(
      Location{.chunkUuid = std::string(16, '\x01'), .offset = Varint64(100), .size = Varint64(4096)});
  record.locations.push_back(
      Location{.chunkUuid = std::string(16, '\x02'), .offset = Varint64(0), .size = Varint64(8192)});
  record.crc32 = 0xDEADBEEF;
  record.tags["env"] = "prod";
  record.tags["version"] = "2";
  record.chunkChainTableId = Varint32(42);
  record.chunkChainTableVersion = Varint32(7);
  record.createTimestampUs = 1700000000000000ULL;

  auto serialized = serde::serialize(record);
  KeyRecord deserialized;
  auto result = serde::deserialize(deserialized, serialized);
  ASSERT_TRUE(result.hasValue());

  ASSERT_EQ(deserialized.locations.size(), 2u);
  EXPECT_EQ(deserialized.locations[0].chunkUuid, std::string(16, '\x01'));
  EXPECT_EQ(uint64_t(deserialized.locations[0].offset), 100u);
  EXPECT_EQ(uint64_t(deserialized.locations[0].size), 4096u);
  EXPECT_EQ(deserialized.locations[1].chunkUuid, std::string(16, '\x02'));
  EXPECT_EQ(uint64_t(deserialized.locations[1].offset), 0u);
  EXPECT_EQ(uint64_t(deserialized.locations[1].size), 8192u);
  EXPECT_EQ(deserialized.crc32, 0xDEADBEEFu);
  EXPECT_EQ(deserialized.tags.size(), 2u);
  EXPECT_EQ(deserialized.tags["env"], "prod");
  EXPECT_EQ(deserialized.tags["version"], "2");
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableId), 42u);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableVersion), 7u);
  EXPECT_EQ(deserialized.createTimestampUs, 1700000000000000ULL);
}

TEST(BlobKvSerde, EmptyValueWithTagsRoundTrip) {
  KeyRecord record;
  record.tags["kind"] = "empty";
  record.chunkChainTableId = Varint32(42);
  record.chunkChainTableVersion = Varint32(7);
  record.createTimestampUs = 1700000000000001ULL;

  auto serialized = serde::serialize(record);
  KeyRecord deserialized;
  ASSERT_TRUE(serde::deserialize(deserialized, serialized).hasValue());
  EXPECT_TRUE(deserialized.locations.empty());
  EXPECT_FALSE(deserialized.tombstone);
  EXPECT_EQ(deserialized.crc32, 0u);
  EXPECT_EQ(deserialized.tags, record.tags);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableId), 42u);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableVersion), 7u);
  EXPECT_EQ(deserialized.createTimestampUs, record.createTimestampUs);
  EXPECT_EQ(serde::serialize(deserialized), serialized);
}

TEST(BlobKvSerde, TombstoneRoundTrip) {
  KeyRecord record;
  record.tombstone = true;
  record.createTimestampUs = 200;
  auto decoded = KeyRecord::unpackFrom(serde::serialize(record));
  ASSERT_TRUE(decoded.hasValue()) << decoded.error().describe();
  EXPECT_TRUE(decoded->tombstone);
  EXPECT_EQ(decoded->createTimestampUs, 200u);
  EXPECT_TRUE(decoded->locations.empty());
  EXPECT_TRUE(decoded->tags.empty());
  EXPECT_EQ(decoded->crc32, 0u);
  EXPECT_LE(serde::serialize(record).size(), keyRecordMaxSerdeSize({}, 0));
}

TEST(BlobKvSerde, TombstoneRejectsValueFields) {
  KeyRecord record;
  record.tombstone = true;
  record.locations.push_back(Location{.chunkUuid = std::string(16, 'x'), .offset = 0, .size = 1});
  EXPECT_TRUE(validateTombstoneRecord(record).hasError());
  record.locations.clear();
  record.crc32 = 1;
  EXPECT_TRUE(validateTombstoneRecord(record).hasError());
  record.crc32 = 0;
  record.tags["invalid"] = "tombstone";
  EXPECT_TRUE(validateTombstoneRecord(record).hasError());
}

TEST(BlobKvSerde, KeyRecordRejectsTruncatedEncoding) {
  KeyRecord record;
  record.locations.push_back({.chunkUuid = std::string(16, 'a'), .offset = 0, .size = 1});
  record.chunkChainTableId = 1;
  record.chunkChainTableVersion = 1;
  const auto valid = serde::serialize(record);
  ASSERT_TRUE(KeyRecord::unpackFrom(valid).hasValue());
  ASSERT_TRUE(decodeMetaChunkRecord(valid).hasValue());

  KeyRecord badTombstone;
  badTombstone.tombstone = true;
  badTombstone.crc32 = 1;
  auto rejectedTombstone = decodeMetaChunkRecord(serde::serialize(badTombstone));
  ASSERT_TRUE(rejectedTombstone.hasError());
  EXPECT_EQ(rejectedTombstone.error().code(), StatusCode::kDataCorruption);

  for (size_t size = 0; size < valid.size(); ++size) {
    SCOPED_TRACE(size);
    EXPECT_TRUE(KeyRecord::unpackFrom(std::string_view(valid).substr(0, size)).hasError());
  }
}

TEST(BlobKvSerde, InlineMetaChunkRoundTripAndValidation) {
  const std::string payload = "hello inline blobkv";
  KeyRecord record;
  record.tags = {{"k", "v"}};
  record.createTimestampUs = 42;
  record.inlineSize = Varint32(static_cast<uint32_t>(payload.size()));
  record.crc32 = 0x12345678u;

  const auto encoded =
      encodeMetaChunk(record,
                      std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(payload.data()), payload.size()),
                      /*computeCrc32c=*/false);
  ASSERT_LE(encoded.size(), keyRecordMaxSerdeSize(record.tags, /*numLocations=*/0) + payload.size());

  auto decoded = decodeMetaChunkRecord(encoded);
  ASSERT_TRUE(decoded.hasValue()) << decoded.error().describe();
  EXPECT_TRUE(decoded->isInlineValue());
  EXPECT_EQ(static_cast<uint32_t>(decoded->inlineSize), payload.size());
  EXPECT_EQ(std::string_view(encoded).substr(encoded.size() - static_cast<size_t>(decoded->inlineSize)), payload);

  // Truncated or extra trailing bytes are rejected when inlineSize > 0.
  EXPECT_TRUE(decodeMetaChunkRecord(std::string_view(encoded).substr(0, encoded.size() - 1)).hasError());
  EXPECT_TRUE(decodeMetaChunkRecord(encoded + "x").hasError());

  // Inline record cannot carry HDD locations or chunk chain route.
  KeyRecord badInline = record;
  badInline.locations.push_back(Location{.chunkUuid = std::string(16, 'a'), .offset = 0, .size = 1});
  EXPECT_TRUE(decodeMetaChunkRecord(serde::serialize(badInline)).hasError());
  badInline.locations.clear();
  badInline.chunkChainTableVersion = 1;
  EXPECT_TRUE(decodeMetaChunkRecord(serde::serialize(badInline)).hasError());

  // Tombstone cannot carry inlineSize > 0.
  KeyRecord badTombstone;
  badTombstone.tombstone = true;
  badTombstone.inlineSize = 1;
  EXPECT_TRUE(validateTombstoneRecord(badTombstone).hasError());
}

TEST(BlobKvSerde, KeyRecordUsesSerdeDefaultsForMissingTrailingFields) {
  for (const auto &bytes : {std::string(1, '\0'), std::string("\x01\x00", 2)}) {
    auto decoded = KeyRecord::unpackFrom(bytes);
    ASSERT_TRUE(decoded.hasValue());
    EXPECT_EQ(serde::serialize(*decoded), serde::serialize(KeyRecord{}));
  }

  KeyRecord record;
  record.locations.push_back({.chunkUuid = std::string(16, 'a'), .offset = 7, .size = 64});
  record.crc32 = 42;
  const auto bytes = encodeTableBody(serde::serialize(record.locations) + serde::serialize(record.crc32));
  auto decoded = KeyRecord::unpackFrom(bytes);
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_EQ(serde::serialize(*decoded), serde::serialize(record));
}

TEST(BlobKvSerde, KeyRecordAcceptsUnknownTrailingFields) {
  KeyRecord record;
  record.locations.push_back({.chunkUuid = std::string(16, 'a'), .offset = 7, .size = 64});
  record.tags = {{"kind", "image"}};
  record.chunkChainTableId = 1;
  record.chunkChainTableVersion = 2;
  record.createTimestampUs = 123;
  const auto extension = serde::serialize(std::string("future-field"));
  for (const bool extendLocation : {false, true}) {
    auto bytes = serde::serialize(record);
    if (extendLocation) {
      const auto location = serde::serialize(record.locations.front());
      serde::In<std::string_view> input(location);
      auto body = input.parseTable();
      ASSERT_TRUE(body.hasValue());
      const auto extendedLocation = encodeTableBody(std::string(body->str()) + extension);
      bytes = replaceFieldBytes(record, "locations", serde::serialize(Varint32(1)) + extendedLocation);
    }
    serde::In<std::string_view> input(bytes);
    auto body = input.parseTable();
    ASSERT_TRUE(body.hasValue());
    const auto extended = encodeTableBody(std::string(body->str()) + extension);
    auto decoded = KeyRecord::unpackFrom(extended);
    ASSERT_TRUE(decoded.hasValue());
    EXPECT_EQ(serde::serialize(*decoded), serde::serialize(record));
    EXPECT_NE(serde::serialize(*decoded), extended);
  }
}

TEST(BlobKvSerde, KeyRecordUsesSerdeVarintAndTagMapSemantics) {
  KeyRecord record;
  record.locations.push_back({.chunkUuid = std::string(16, 'a'), .offset = 0, .size = 64});
  const auto bytes = serde::serialize(record);
  serde::In<std::string_view> input(bytes);
  auto body = input.parseTable();
  ASSERT_TRUE(body.hasValue());
  Varint64 count;
  ASSERT_TRUE(serde::deserialize(count, *body).hasValue());
  ASSERT_EQ(count, 1u);
  // A longer encoding of the same count is accepted by serde.
  const auto overlong = encodeTableBody(std::string("\x81\x00", 2) + std::string(body->str()));
  auto decoded = KeyRecord::unpackFrom(overlong);
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_EQ(serde::serialize(*decoded), bytes);

  const std::vector<std::pair<std::string, std::string>> tags = {{"z", "last"}, {"a", "first"}, {"a", "duplicate"}};
  auto reordered = KeyRecord::unpackFrom(replaceFieldBytes(record, "tags", serde::serialize(tags)));
  ASSERT_TRUE(reordered.hasValue());
  EXPECT_EQ(reordered->tags, (std::map<std::string, std::string>{{"a", "first"}, {"z", "last"}}));
}

TEST(BlobKvSerde, PendingRecordRoundTrip) {
  PendingRecord record;
  record.createTimestampUs = 1700000000000000ULL;
  record.chunkUuids = {std::string(16, '\x01'), std::string(16, '\x02')};
  record.keys = {"", std::string("binary\0key", 10)};
  record.chunkChainTableId = Varint32(42);
  record.chunkChainTableVersion = Varint32(7);

  auto serialized = serde::serialize(record);
  auto result = deserializePendingRecord(serialized);
  ASSERT_TRUE(result.hasValue());
  const auto &deserialized = *result;

  EXPECT_EQ(deserialized.kind, PendingKind::kAllocation);
  EXPECT_EQ(deserialized.checkMode, PendingCheckMode::kAllKeys);
  EXPECT_EQ(deserialized.keys, record.keys);
  EXPECT_EQ(deserialized.createTimestampUs, 1700000000000000ULL);
  ASSERT_EQ(deserialized.chunkUuids.size(), 2u);
  EXPECT_EQ(deserialized.chunkUuids[0], std::string(16, '\x01'));
  EXPECT_EQ(deserialized.chunkUuids[1], std::string(16, '\x02'));
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableId), 42u);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableVersion), 7u);
  EXPECT_EQ(serde::serialize(deserialized), serialized);
}

TEST(BlobKvSerde, RemoveRefRoundTrip) {
  PendingRecord record;
  record.kind = PendingKind::kRemoveRef;
  record.checkMode = PendingCheckMode::kHintKeysFirst;
  record.keys = {""};
  record.chunkUuids = {std::string(16, 'a'), std::string(16, 'b')};
  record.chunkChainTableId = 1;
  record.chunkChainTableVersion = 2;
  auto decoded = deserializePendingRecord(serde::serialize(record));
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_EQ(decoded->kind, PendingKind::kRemoveRef);
  EXPECT_EQ(decoded->checkMode, PendingCheckMode::kHintKeysFirst);
  EXPECT_EQ(decoded->keys, record.keys);
  EXPECT_EQ(decoded->chunkUuids, record.chunkUuids);
}

TEST(BlobKvSerde, PendingGoldenWireExamples) {
  PendingRecord record;
  record.createTimestampUs = 1;
  record.chunkUuids = {std::string(16, '\x11')};
  record.chunkChainTableId = 17;
  record.chunkChainTableVersion = 23;
  const auto allocation = std::string("\x1f\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x01\x10", 13) +
                          std::string(16, '\x11') + std::string("\x00\x11\x17", 3);
  const auto decoded = deserializePendingRecord(allocation);
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_EQ(decoded->keys, record.keys);
  EXPECT_TRUE(decoded->refs.empty());
  EXPECT_TRUE(decoded->blobLengths.empty());
  EXPECT_TRUE(decoded->footerLengths.empty());
  // Historical layout with refs present, before the length fields were appended.
  const auto withRefs = std::string("\x20") + allocation.substr(1) + std::string(1, '\0');
  auto previous = deserializePendingRecord(withRefs);
  ASSERT_TRUE(previous.hasValue());
  EXPECT_TRUE(previous->blobLengths.empty());
  EXPECT_TRUE(previous->footerLengths.empty());

  record.kind = PendingKind::kRemoveRef;
  record.checkMode = PendingCheckMode::kHintKeysFirst;
  record.keys = {std::string("a\0b", 3)};
  const auto removed = std::string("\x23\x01\x01\x01\x00\x00\x00\x00\x00\x00\x00\x01\x10", 13) +
                       std::string(16, '\x11') +
                       std::string(
                           "\x01\x03"
                           "a\0b"
                           "\x11\x17",
                           7);
  EXPECT_TRUE(deserializePendingRecord(removed).hasValue());
  EXPECT_TRUE(deserializePendingRecord(removed + std::string(1, '\0')).hasError());
}

TEST(BlobKvSerde, PendingRejectsInvalidStructure) {
  PendingRecord valid;
  valid.keys = {"k"};
  valid.chunkUuids = {std::string(16, 'a')};
  valid.chunkChainTableId = 1;
  valid.chunkChainTableVersion = 1;
  ASSERT_TRUE(deserializePendingRecord(serde::serialize(valid)).hasValue());
  auto rejects = [&](auto mutate) {
    auto record = valid;
    mutate(record);
    auto decoded = deserializePendingRecord(serde::serialize(record));
    ASSERT_TRUE(decoded.hasError());
    EXPECT_EQ(decoded.error().code(), StatusCode::kDataCorruption);
  };
  rejects([](auto &r) { r.kind = static_cast<PendingKind>(255); });
  rejects([](auto &r) { r.checkMode = static_cast<PendingCheckMode>(255); });
  rejects([](auto &r) { r.chunkUuids.clear(); });
  rejects([](auto &r) { r.chunkUuids[0].resize(15); });
  rejects([](auto &r) { r.chunkUuids.push_back(r.chunkUuids[0]); });
  rejects([](auto &r) { r.keys[0].resize(kMaxConfigurableKeyLen + 1, 'x'); });
  rejects([](auto &r) { r.keys.push_back(r.keys[0]); });
  {
    auto maxKeyRecord = valid;
    maxKeyRecord.keys[0].assign(kMaxConfigurableKeyLen, 'x');
    EXPECT_TRUE(deserializePendingRecord(serde::serialize(maxKeyRecord)).hasValue());
  }
  for (auto kind : {PendingKind::kAllocation, PendingKind::kRemoveRef}) {
    auto record = valid;
    record.kind = kind;
    record.keys.push_back("other");
    for (auto mode : {PendingCheckMode::kAllKeys, PendingCheckMode::kHintKeysFirst}) {
      record.checkMode = mode;
      auto decoded = deserializePendingRecord(serde::serialize(record));
      ASSERT_TRUE(decoded.hasValue());
      EXPECT_EQ(decoded->checkMode, mode);
      auto withoutHints = record;
      withoutHints.keys.clear();
      auto emptyDecoded = deserializePendingRecord(serde::serialize(withoutHints));
      EXPECT_EQ(emptyDecoded.hasValue(), mode == PendingCheckMode::kAllKeys);
    }
  }

  auto bytes = serde::serialize(valid);
  EXPECT_TRUE(deserializePendingRecord(bytes + "extra").hasError());
  for (size_t size = 0; size < bytes.size(); ++size) {
    EXPECT_TRUE(deserializePendingRecord(std::string_view(bytes).substr(0, size)).hasError());
  }
}

DEFINE_SERDE_HELPER_STRUCT(PendingWithInvalidChunkCount) {
  SERDE_STRUCT_FIELD(kind, PendingKind::kAllocation);
  SERDE_STRUCT_FIELD(checkMode, PendingCheckMode::kAllKeys);
  SERDE_STRUCT_FIELD(createTimestampUs, uint64_t{});
  SERDE_STRUCT_FIELD(chunkCount, Varint32{UINT32_MAX});
};

DEFINE_SERDE_HELPER_STRUCT(PendingWithInvalidKeyCount) {
  SERDE_STRUCT_FIELD(kind, PendingKind::kAllocation);
  SERDE_STRUCT_FIELD(checkMode, PendingCheckMode::kAllKeys);
  SERDE_STRUCT_FIELD(createTimestampUs, uint64_t{});
  SERDE_STRUCT_FIELD(chunks, (std::vector<std::string>{std::string(16, 'a')}));
  SERDE_STRUCT_FIELD(keyCount, Varint32{UINT32_MAX});
};

TEST(BlobKvSerde, PendingBoundsCountsBeforeAllocating) {
  auto invalidChunks = deserializePendingRecord(serde::serialize(PendingWithInvalidChunkCount{}));
  ASSERT_TRUE(invalidChunks.hasError());
  EXPECT_EQ(invalidChunks.error().code(), StatusCode::kDataCorruption);
  auto invalidKeys = deserializePendingRecord(serde::serialize(PendingWithInvalidKeyCount{}));
  ASSERT_TRUE(invalidKeys.hasError());
  EXPECT_EQ(invalidKeys.error().code(), StatusCode::kDataCorruption);
}

TEST(BlobKvSerde, PendingReferencesAreOptionalAndValidated) {
  PendingRecord record;
  record.kind = PendingKind::kRemoveRef;
  record.keys = {"key"};
  record.chunkUuids = {std::string(16, 'a')};
  record.chunkChainTableId = 1;
  record.chunkChainTableVersion = 1;
  record.refs = {{.size = Varint64(100)}};
  auto decoded = deserializePendingRecord(serde::serialize(record));
  ASSERT_TRUE(decoded.hasValue());
  ASSERT_EQ(decoded->refs.size(), 1);
  EXPECT_EQ(uint64_t(decoded->refs.front().size), 100);
  record.refs.push_back(record.refs.front());  // Replay is harmless.
  EXPECT_TRUE(deserializePendingRecord(serde::serialize(record)));
  record.refs.back().offset = 1;
  EXPECT_FALSE(deserializePendingRecord(serde::serialize(record)));
  record.refs.pop_back();
  record.refs.front().chunkIndex = 1;
  EXPECT_FALSE(deserializePendingRecord(serde::serialize(record)));
  record.refs.front().chunkIndex = 0;
  record.refs.front().keyIndex = 1;
  EXPECT_FALSE(deserializePendingRecord(serde::serialize(record)));
  record.refs.front().keyIndex = 0;
  record.kind = PendingKind::kAllocation;
  EXPECT_FALSE(deserializePendingRecord(serde::serialize(record)));
  EXPECT_FALSE(deserializePendingRecord(replaceFieldBytes(record, "refs", serde::serialize(Varint32(UINT32_MAX)))));
}

TEST(BlobKvSerde, AllocationLengthsRoundTripAndBoundNewArrays) {
  PendingRecord record;
  record.chunkUuids = {std::string(16, 'a'), std::string(16, 'b')};
  record.blobLengths = {Varint32(65536), Varint32(16777216)};
  record.footerLengths = {Varint32(113), Varint32(117)};
  auto decoded = deserializePendingRecord(serde::serialize(record));
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_EQ(decoded->blobLengths, record.blobLengths);
  EXPECT_EQ(decoded->footerLengths, record.footerLengths);
  for (auto field : {"blobLengths", "footerLengths"}) {
    EXPECT_FALSE(deserializePendingRecord(replaceFieldBytes(record, field, serde::serialize(Varint32(UINT32_MAX)))));
  }
}

// An Allocation with two chunks of 3 and 2 entries, closed with the second entry unpublished.
PendingRecord closedAllocation() {
  PendingRecord record;
  record.createTimestampUs = 1;
  record.chunkUuids = {std::string(16, 'a'), std::string(16, 'b')};
  record.chunkChainTableId = 1;
  record.chunkChainTableVersion = 1;
  record.blobLengths = {Varint32(4096), Varint32(4096)};
  record.footerLengths = {Varint32(200), Varint32(150)};
  record.outcome = AllocationOutcome{};
  record.outcome->entryCounts = {3, 2};
  record.outcome->entryLengths = {10, 10, 30, 50, 50};
  record.outcome->unpublishedBitmap = {0b10};
  record.outcome->publishedKeys = 4;
  record.outcome->publishedBytes = 140;
  return record;
}

// The Allocation fields an older program knows: everything before outcome.
DEFINE_SERDE_HELPER_STRUCT(PendingRecordWithoutOutcome) {
  SERDE_STRUCT_FIELD(kind, PendingKind::kAllocation);
  SERDE_STRUCT_FIELD(checkMode, PendingCheckMode::kAllKeys);
  SERDE_STRUCT_FIELD(createTimestampUs, uint64_t{});
  SERDE_STRUCT_FIELD(chunkUuids, std::vector<std::string>{});
  SERDE_STRUCT_FIELD(keys, std::vector<std::string>{});
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(refs, std::vector<PendingRef>{});
  SERDE_STRUCT_FIELD(blobLengths, std::vector<Varint32>{});
  SERDE_STRUCT_FIELD(footerLengths, std::vector<Varint32>{});
};

TEST(BlobKvSerde, AllocationOutcomeRoundTrip) {
  const auto record = closedAllocation();
  auto decoded = deserializePendingRecord(serde::serialize(record));
  ASSERT_TRUE(decoded.hasValue()) << decoded.error().describe();
  EXPECT_EQ(serde::serialize(*decoded), serde::serialize(record));

  // Not closed, and closed without lengths or unpublished entries.
  auto open = record;
  open.outcome.reset();
  auto decodedOpen = deserializePendingRecord(serde::serialize(open));
  ASSERT_TRUE(decodedOpen.hasValue());
  EXPECT_FALSE(decodedOpen->outcome.has_value());
  auto bare = record;
  bare.outcome->entryLengths.clear();
  bare.outcome->unpublishedBitmap.clear();
  EXPECT_TRUE(deserializePendingRecord(serde::serialize(bare)));
}

TEST(BlobKvSerde, AllocationEntriesAreNumberedAcrossTheGroup) {
  const auto record = closedAllocation();
  const auto ranges = allocationEntryRanges(*record.outcome);
  ASSERT_EQ(ranges.size(), 2u);
  EXPECT_EQ(ranges[0].begin, 0u);
  EXPECT_EQ(ranges[0].end, 3u);
  EXPECT_EQ(ranges[1].begin, 3u);
  EXPECT_EQ(ranges[1].end, 5u);
  EXPECT_TRUE(allocationEntryRanges(AllocationOutcome{}).empty());
  for (uint64_t entry = 0; entry < 5; ++entry) {
    EXPECT_EQ(record.outcome->isUnpublished(entry), entry == 1) << entry;
  }
  EXPECT_FALSE(AllocationOutcome{}.isUnpublished(1));
  EXPECT_FALSE(record.outcome->isUnpublished(64));  // Beyond the bitmap: published, never retired.
}

TEST(BlobKvSerde, AllocationOutcomeIsCompatibleBothWays) {
  // Old bytes decode without an outcome.
  PendingRecordWithoutOutcome old;
  old.createTimestampUs = 1;
  old.chunkUuids = {std::string(16, 'a')};
  old.chunkChainTableId = 1;
  old.chunkChainTableVersion = 1;
  old.blobLengths = {Varint32(4096)};
  old.footerLengths = {Varint32(200)};
  auto decoded = deserializePendingRecord(serde::serialize(old));
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_FALSE(decoded->outcome.has_value());

  // An old reader ignores the tail of a closed record.
  const auto record = closedAllocation();
  auto ignored = deserializeMaintenanceRecord<PendingRecordWithoutOutcome>(serde::serialize(record));
  ASSERT_TRUE(ignored.hasValue());
  EXPECT_EQ(ignored->chunkUuids, record.chunkUuids);
  EXPECT_EQ(ignored->blobLengths, record.blobLengths);
  EXPECT_EQ(ignored->footerLengths, record.footerLengths);
}

TEST(BlobKvSerde, AllocationLayoutAndOutcomeValidation) {
  const std::vector<std::pair<std::string, std::function<void(PendingRecord &)>>> invalid{
      {"outcome on RemoveRef",
       [](auto &r) {
         r.kind = PendingKind::kRemoveRef;
         r.checkMode = PendingCheckMode::kHintKeysFirst;
         r.keys = {"key"};
       }},
      {"no entryCounts",
       [](auto &r) {
         r.outcome->entryCounts.clear();
         r.outcome->entryLengths.clear();
       }},
      {"counts differ from chunks", [](auto &r) { r.outcome->entryCounts.pop_back(); }},
      {"chunk without entries", [](auto &r) { r.outcome->entryCounts[0] = 0; }},
      {"lengths differ from entries", [](auto &r) { r.outcome->entryLengths.pop_back(); }},
      {"empty entry", [](auto &r) { r.outcome->entryLengths[0] = 0; }},
      {"more keys than entries", [](auto &r) { r.outcome->publishedKeys = 6; }},
      {"keys without bytes", [](auto &r) { r.outcome->publishedBytes = 0; }},
      {"bytes without keys", [](auto &r) { r.outcome->publishedKeys = 0; }},
      {"bytes beyond lengths", [](auto &r) { r.outcome->publishedBytes = 151; }},
      // The zero-bit entries hold 140 bytes; publishedBytes must equal that, not merely stay below the total.
      {"bytes above published lengths", [](auto &r) { r.outcome->publishedBytes = 141; }},
      {"bytes below published lengths", [](auto &r) { r.outcome->publishedBytes = 139; }},
      {"keys with every entry unpublished",
       [](auto &r) {
         r.outcome->unpublishedBitmap = {0b11111};
         r.outcome->publishedKeys = 1;
         r.outcome->publishedBytes = 1;
       }},
      {"no keys with a published entry",
       [](auto &r) {
         r.outcome->publishedKeys = 0;
         r.outcome->publishedBytes = 0;
       }},
      {"more keys than published entries", [](auto &r) { r.outcome->publishedKeys = 5; }},
      {"bitmap too long", [](auto &r) { r.outcome->unpublishedBitmap.push_back(0); }},
      {"bit beyond entries", [](auto &r) { r.outcome->unpublishedBitmap[0] = uint64_t(1) << 5; }},
  };
  for (const auto &[name, mutate] : invalid) {
    SCOPED_TRACE(name);
    auto record = closedAllocation();
    mutate(record);
    auto decoded = deserializePendingRecord(serde::serialize(record));
    ASSERT_TRUE(decoded.hasError());
    EXPECT_EQ(decoded.error().code(), StatusCode::kDataCorruption);
  }

  const std::vector<std::pair<std::string, std::function<void(PendingRecord &)>>> valid{
      {"fixture", [](auto &) {}},
      {"all-zero bitmap",
       [](auto &r) {
         r.outcome->unpublishedBitmap = {0};
         r.outcome->publishedKeys = 5;
         r.outcome->publishedBytes = 150;
       }},
      {"every entry unpublished",
       [](auto &r) {
         r.outcome->unpublishedBitmap = {0b11111};
         r.outcome->publishedKeys = 0;
         r.outcome->publishedBytes = 0;
       }},
      // Without lengths, fewer keys than zero bits is still consistent.
      {"keys below published entries without lengths",
       [](auto &r) {
         r.outcome->entryLengths.clear();
         r.outcome->publishedKeys = 1;
       }},
  };
  for (const auto &[name, mutate] : valid) {
    SCOPED_TRACE(name);
    auto record = closedAllocation();
    mutate(record);
    auto decoded = deserializePendingRecord(serde::serialize(record));
    EXPECT_TRUE(decoded.hasValue()) << decoded.error().describe();
  }
}

TEST(BlobKvSerde, AllocationOutcomeArraysAreBounded) {
  // The outcome's arrays are memcpyable, so serde rejects a count beyond the remaining bytes before allocating.
  const auto record = closedAllocation();
  const auto outcome = serde::serialize(*record.outcome);
  const auto optional = serde::serialize(record.outcome);
  ASSERT_TRUE(optional.ends_with(outcome));
  const auto presence = optional.substr(0, optional.size() - outcome.size());
  for (auto field : {"entryCounts", "entryLengths", "unpublishedBitmap"}) {
    SCOPED_TRACE(field);
    const auto huge = replaceFieldBytes(*record.outcome, field, serde::serialize(Varint32(UINT32_MAX)));
    EXPECT_FALSE(deserializePendingRecord(replaceFieldBytes(record, "outcome", presence + huge)));
  }
}

TEST(BlobKvSerde, VarintCompactness) {
  // Varint64 should serialize small values in fewer bytes than fixed-width.
  Location small;
  small.chunkUuid = std::string(16, '\x00');
  small.offset = Varint64(1234);
  small.size = Varint64(65536);

  Location large;
  large.chunkUuid = std::string(16, '\x00');
  large.offset = Varint64(0xFFFFFFFFFFFFFFULL);
  large.size = Varint64(0xFFFFFFFFFFFFFFULL);

  auto smallSerialized = serde::serialize(small);
  auto largeSerialized = serde::serialize(large);
  // Small values should take fewer bytes than large values
  EXPECT_LT(smallSerialized.size(), largeSerialized.size());
}

TEST(BlobKvSerde, KeyRecordEmptyLocations) {
  KeyRecord record;
  // All default values

  auto serialized = serde::serialize(record);
  KeyRecord deserialized;
  auto result = serde::deserialize(deserialized, serialized);
  ASSERT_TRUE(result.hasValue());

  EXPECT_TRUE(deserialized.locations.empty());
  EXPECT_EQ(deserialized.crc32, 0u);
  EXPECT_TRUE(deserialized.tags.empty());
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableId), 0u);
  EXPECT_EQ(uint32_t(deserialized.chunkChainTableVersion), 0u);
}

TEST(BlobKvSerde, LocationRoundTrip) {
  Location loc;
  loc.chunkUuid = "0123456789abcdef";           // 16 bytes
  loc.offset = Varint64(16 * 1024 * 1024 - 1);  // near 16MiB
  loc.size = Varint64(1);

  auto serialized = serde::serialize(loc);
  Location deserialized;
  auto result = serde::deserialize(deserialized, serialized);
  ASSERT_TRUE(result.hasValue());

  EXPECT_EQ(deserialized.chunkUuid, "0123456789abcdef");
  EXPECT_EQ(uint64_t(deserialized.offset), 16u * 1024 * 1024 - 1);
  EXPECT_EQ(uint64_t(deserialized.size), 1u);
}

// ============================================================================
// MetaChunkId encoding tests
// ============================================================================

TEST(BlobKvSerde, MetaChunkIdLexOrder) {
  const auto table = Uuid::random();
  auto id1 = makeMetaChunkId(table, "aaa");
  auto id2 = makeMetaChunkId(table, "bbb");
  auto id3 = makeMetaChunkId(table, "zzz");
  EXPECT_LT(id1.data(), id2.data());
  EXPECT_LT(id2.data(), id3.data());
}

TEST(BlobKvSerde, MetaChunkIdLengthPrefixParticipatesInOrder) {
  // The LE16 length prefix participates in ordering; only contiguity, not raw-key
  // lexicographic order, is part of the MetaChunkId contract.
  const auto table = Uuid::random();
  auto id1 = makeMetaChunkId(table, "a");
  auto id2 = makeMetaChunkId(table, "aa");
  auto id3 = makeMetaChunkId(table, "b");
  EXPECT_LT(id1.data(), id2.data());
  EXPECT_LT(id3.data(), id2.data());
}

// ============================================================================
// keyRecordMaxSerdeSize bound tests
//
// planPack relies on keyRecordMaxSerdeSize being a STRICT upper bound of
// serde::serialize(record).size() — an underestimate lets a request through
// planning whose KeyRecord then exceeds key_max_meta_chunk_size at publication,
// leaving orphan HDD data. These tests construct adversarial records (worst
// varint widths) and verify the bound holds.
// ============================================================================

namespace {

/// Build a single-Location KeyRecord for publication, with
/// adversarial field values maximizing every varint width.
KeyRecord makeWorstCaseRecord(const std::map<std::string, std::string> &tags, size_t numLocations = 1) {
  KeyRecord record;
  Location loc;
  loc.chunkUuid = std::string(16, '\xFF');
  loc.offset = Varint64(16ULL * 1024 * 1024 - 1);  // 16MiB-1 → 4B varint
  loc.size = Varint64(16ULL * 1024 * 1024 - 1);
  record.locations.assign(numLocations, loc);
  record.crc32 = 0xFFFFFFFFu;
  record.tags = tags;
  record.chunkChainTableId = Varint32(UINT32_MAX);       // 5B varint
  record.chunkChainTableVersion = Varint32(UINT32_MAX);  // 5B varint
  record.createTimestampUs = UINT64_MAX;
  record.inlineSize = Varint32(UINT32_MAX);  // 5B varint
  return record;
}

void expectBoundHolds(const std::map<std::string, std::string> &tags, size_t numLocations = 1) {
  auto record = makeWorstCaseRecord(tags, numLocations);
  auto serialized = serde::serialize(record);
  EXPECT_GE(keyRecordMaxSerdeSize(tags, numLocations), serialized.size())
      << "estimate must be a strict upper bound; tags count = " << tags.size();
  // Guard against over-conservatism too: slack eats into the tags budget.
  EXPECT_LE(keyRecordMaxSerdeSize(tags, numLocations) - serialized.size(), 32u + numLocations)
      << "estimate drifted too far above the actual size";
}

}  // namespace

TEST(BlobKvSerde, KeyRecordMaxSerdeSizeNoTags) { expectBoundHolds({}); }

TEST(BlobKvSerde, KeyRecordMaxSerdeSizeMultipleLocations) { expectBoundHolds({}, 17); }

TEST(BlobKvSerde, KeyRecordMaxSerdeSizeTypicalTags) {
  expectBoundHolds({{"env", "prod"}, {"model", "example-v3"}, {"version", "20010101"}});
}

TEST(BlobKvSerde, KeyRecordMaxSerdeSizeVarintBoundaryTagLengths) {
  // String lengths straddling the varint32 1B/2B boundary (127/128) and the
  // 2B/3B boundary (16383/16384) — varint32WireSize() branch coverage on both sides.
  expectBoundHolds({{std::string(127, 'k'), std::string(128, 'v')}});
  expectBoundHolds({{std::string(128, 'k'), std::string(127, 'v')}});
  expectBoundHolds({{std::string(100, 'k'), std::string(16383, 'v')}});
  expectBoundHolds({{std::string(100, 'k'), std::string(16384, 'v')}});
  expectBoundHolds({{std::string(100, 'k'), std::string(60000, 'v')}});
}

TEST(BlobKvSerde, KeyRecordMaxSerdeSizeManySmallTags) {
  std::map<std::string, std::string> tags;
  for (int i = 0; i < 200; i++) {
    tags[fmt::format("tag-{:03d}", i)] = fmt::format("value-{:03d}", i);
  }
  expectBoundHolds(tags);
}

}  // namespace
}  // namespace hf3fs::blob_kv
