#include <cstring>
#include <folly/hash/Checksum.h>
#include <gtest/gtest.h>
#include <string>
#include <utility>
#include <vector>

#include "client/blob_kv/ChunkFooter.h"
#include "common/utils/coding.h"

namespace hf3fs::blob_kv {
namespace {

/// Helper: serialize a footer into a right-sized buffer (TailRecord = exact
/// wire size, no padding).
std::vector<uint8_t> serializeToBuf(const ChunkFooter &footer) {
  std::vector<uint8_t> buf(footer.wireSize());
  auto res = footer.serializeInto(buf.data(), buf.size());
  EXPECT_TRUE(res.hasValue());
  if (res.hasValue()) {
    EXPECT_EQ(*res, buf.size());
  }
  return buf;
}

TEST(BlobKvChunkFooter, BudgetBounds) {
  EXPECT_FALSE(ChunkFooter::validateBudget(0, 0));
  EXPECT_FALSE(ChunkFooter::validateBudget(1024, ChunkFooter::TRAILER_SIZE - 1));
  EXPECT_TRUE(ChunkFooter::validateBudget(1024, ChunkFooter::TRAILER_SIZE));
  EXPECT_TRUE(ChunkFooter::validateBudget(1024, 1023));
  EXPECT_FALSE(ChunkFooter::validateBudget(1024, 1024));
  EXPECT_FALSE(ChunkFooter::validateBudget(1024, 1025));
}

TEST(BlobKvChunkFooter, SerializeDeserializeRoundTrip) {
  ChunkFooter footer;
  footer.tablePrefix = "tbl";
  footer.entries.push_back(FooterEntry{.key = "key_abc", .offset = 0, .size = 1024, .crc32 = 0x12345678, .tags = {}});
  footer.entries.push_back(
      FooterEntry{.key = "longer_key_xyz", .offset = 1024, .size = 4096, .crc32 = 0xDEADBEEF, .tags = {}});
  footer.entries.push_back(FooterEntry{.key = "k", .offset = 5120, .size = 7, .crc32 = 0x00000001, .tags = {}});

  auto buf = serializeToBuf(footer);

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  ASSERT_TRUE(deserialized.hasValue());

  EXPECT_EQ(deserialized->version, ChunkFooter::VERSION);
  EXPECT_EQ(deserialized->tablePrefix, "tbl");
  ASSERT_EQ(deserialized->entries.size(), 3u);

  EXPECT_EQ(deserialized->entries[0].key, "key_abc");
  EXPECT_EQ(deserialized->entries[0].offset, 0u);
  EXPECT_EQ(deserialized->entries[0].size, 1024u);
  EXPECT_EQ(deserialized->entries[0].crc32, 0x12345678u);

  EXPECT_EQ(deserialized->entries[1].key, "longer_key_xyz");
  EXPECT_EQ(deserialized->entries[1].offset, 1024u);
  EXPECT_EQ(deserialized->entries[1].size, 4096u);
  EXPECT_EQ(deserialized->entries[1].crc32, 0xDEADBEEFu);

  EXPECT_EQ(deserialized->entries[2].key, "k");
  EXPECT_EQ(deserialized->entries[2].offset, 5120u);
  EXPECT_EQ(deserialized->entries[2].size, 7u);
  EXPECT_EQ(deserialized->entries[2].crc32, 0x00000001u);
}

TEST(BlobKvChunkFooter, TimestampRoundTrip) {
  ChunkFooter footer;
  footer.tablePrefix = "tbl";
  footer.createTimestampUs = 1'760'000'000'123'456ull;
  footer.entries.push_back(FooterEntry{.key = "k", .offset = 0, .size = 8, .crc32 = 1, .tags = {}});

  auto buf = serializeToBuf(footer);
  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  ASSERT_TRUE(deserialized.hasValue());
  EXPECT_EQ(deserialized->createTimestampUs, 1'760'000'000'123'456ull);
}

TEST(BlobKvChunkFooter, MultiPartRoundTrip) {
  ChunkFooter footer;
  footer.tablePrefix = "tbl";
  // Mix single-part and multi-part entries in one footer.
  footer.entries.push_back(FooterEntry{.key = "single", .offset = 0, .size = 100, .crc32 = 1, .tags = {}});
  footer.entries.push_back(
      FooterEntry{.key = "big", .offset = 100, .size = 4096, .crc32 = 2, .partIndex = 1, .partCount = 3, .tags = {}});
  footer.entries.push_back(FooterEntry{.key = "big2",
                                       .offset = 4196,
                                       .size = 2048,
                                       .crc32 = 3,
                                       .partIndex = 0,
                                       .partCount = 2,
                                       .tags = {{"a", "b"}}});

  auto buf = serializeToBuf(footer);
  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  ASSERT_TRUE(deserialized.hasValue());
  ASSERT_EQ(deserialized->entries.size(), 3u);

  EXPECT_FALSE(deserialized->entries[0].isMultiPart());
  EXPECT_EQ(deserialized->entries[0].partIndex, 0);
  EXPECT_EQ(deserialized->entries[0].partCount, 1);

  EXPECT_TRUE(deserialized->entries[1].isMultiPart());
  EXPECT_EQ(deserialized->entries[1].partIndex, 1);
  EXPECT_EQ(deserialized->entries[1].partCount, 3);

  EXPECT_TRUE(deserialized->entries[2].isMultiPart());
  EXPECT_EQ(deserialized->entries[2].partIndex, 0);
  EXPECT_EQ(deserialized->entries[2].partCount, 2);
  EXPECT_EQ(deserialized->entries[2].tags, (std::map<std::string, std::string>{{"a", "b"}}));
}

TEST(BlobKvChunkFooter, DuplicateKeyReportsHexOnWriteAndRead) {
  ChunkFooter footer;
  footer.entries = {{.key = std::string("\0\xff", 2), .offset = 0, .size = 1, .crc32 = 0},
                    {.key = std::string("\0\xfe", 2), .offset = 1, .size = 1, .crc32 = 0}};
  auto bytes = serializeToBuf(footer);
  const size_t secondKey =
      ChunkFooter::bodyFixedWireSize(0) + ChunkFooter::entryWireSize(2, ChunkFooter::tagsWireSize({}), false) + 2;
  bytes[secondKey + 1] = 0xff;
  const size_t bodySize = bytes.size() - ChunkFooter::TRAILER_SIZE;
  EncodeFixed32(reinterpret_cast<char *>(bytes.data()) + bodySize + 4, ~folly::crc32c(bytes.data(), bodySize));
  auto decoded = ChunkFooter::deserializeFromTail(bytes.data(), bytes.size());
  ASSERT_FALSE(decoded);
  EXPECT_NE(decoded.error().describe().find("key_hex=00ff"), std::string::npos);
  footer.entries[1].key = footer.entries[0].key;
  auto encoded = footer.serializeInto(bytes.data(), bytes.size());
  ASSERT_FALSE(encoded);
  EXPECT_NE(encoded.error().describe().find("key_hex=00ff"), std::string::npos);
}

TEST(BlobKvChunkFooter, InvalidPartInfoRejected) {
  for (auto [partIndex, partCount] : {std::pair<uint16_t, uint16_t>{2, 2}, {0, 0}, {1, 1}}) {
    ChunkFooter footer;
    footer.entries.push_back(FooterEntry{.key = "bad",
                                         .offset = 0,
                                         .size = 8,
                                         .crc32 = 1,
                                         .partIndex = partIndex,
                                         .partCount = partCount,
                                         .tags = {}});
    std::vector<uint8_t> buf(footer.wireSize());
    auto res = footer.serializeInto(buf.data(), buf.size());
    EXPECT_TRUE(res.hasError()) << "index=" << partIndex << " count=" << partCount;
  }
}

TEST(BlobKvChunkFooter, TooManyTagsRejected) {
  FooterEntry entry{.key = "tagged", .offset = 0, .size = 8, .crc32 = 1, .tags = {}};
  for (size_t i = 0; i <= ChunkFooter::MAX_TAG_COUNT; i++) {
    entry.tags.emplace(std::to_string(i), "");
  }

  ChunkFooter footer;
  footer.entries.push_back(std::move(entry));
  std::vector<uint8_t> buf(footer.wireSize());
  auto res = footer.serializeInto(buf.data(), buf.size());
  EXPECT_TRUE(res.hasError());
}

TEST(BlobKvChunkFooter, TagsRoundTrip) {
  ChunkFooter footer;
  footer.tablePrefix = "tbl";
  footer.entries.push_back(FooterEntry{.key = "tagged",
                                       .offset = 0,
                                       .size = 100,
                                       .crc32 = 42,
                                       .tags = {{"owner", "alice"}, {"ttl", "3600"}}});
  footer.entries.push_back(FooterEntry{.key = "untagged", .offset = 100, .size = 50, .crc32 = 7, .tags = {}});
  footer.entries.push_back(
      FooterEntry{.key = "empty_tag_value", .offset = 150, .size = 10, .crc32 = 1, .tags = {{"k", ""}}});

  auto buf = serializeToBuf(footer);

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  ASSERT_TRUE(deserialized.hasValue());
  ASSERT_EQ(deserialized->entries.size(), 3u);
  EXPECT_EQ(deserialized->entries[0].tags, (std::map<std::string, std::string>{{"owner", "alice"}, {"ttl", "3600"}}));
  EXPECT_TRUE(deserialized->entries[1].tags.empty());
  EXPECT_EQ(deserialized->entries[2].tags, (std::map<std::string, std::string>{{"k", ""}}));
}

TEST(BlobKvChunkFooter, EmptyFooter) {
  ChunkFooter footer;

  auto buf = serializeToBuf(footer);

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  ASSERT_TRUE(deserialized.hasValue());
  EXPECT_TRUE(deserialized->entries.empty());
  EXPECT_TRUE(deserialized->tablePrefix.empty());
}

TEST(BlobKvChunkFooter, MinimumSizeEntriesRoundTrip) {
  ChunkFooter footer;
  footer.entries.resize(1);
  auto buf = serializeToBuf(footer);
  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  ASSERT_TRUE(deserialized.hasValue());
  EXPECT_EQ(deserialized->entries.size(), 1u);
}

TEST(BlobKvChunkFooter, InvalidKeyCountWithValidCrc) {
  for (uint32_t count : {2u, UINT32_MAX}) {
    for (size_t leadingBytes : {0u, 4096u}) {
      SCOPED_TRACE(fmt::format("count={} leadingBytes={}", count, leadingBytes));
      ChunkFooter footer;
      footer.tablePrefix = "tbl";
      footer.entries.resize(1);
      auto tail = serializeToBuf(footer);
      const size_t bodyLen = tail.size() - ChunkFooter::TRAILER_SIZE;
      EncodeFixed32(
          reinterpret_cast<char *>(tail.data()) + ChunkFooter::bodyFixedWireSize(footer.tablePrefix.size()) - 4,
          count);
      EncodeFixed32(reinterpret_cast<char *>(tail.data()) + bodyLen + 4, ~folly::crc32c(tail.data(), bodyLen));

      std::vector<uint8_t> chunk(leadingBytes, 0x5A);
      chunk.insert(chunk.end(), tail.begin(), tail.end());
      auto deserialized = ChunkFooter::deserializeFromTail(chunk.data(), chunk.size());
      ASSERT_TRUE(deserialized.hasError());
      EXPECT_EQ(deserialized.error().code(), StatusCode::kDataCorruption);
      EXPECT_EQ(deserialized.error().message(), "footer key count exceeds remaining body capacity");
    }
  }
}

TEST(BlobKvChunkFooter, DeserializeFromChunkTail) {
  // Reader contract: the TailRecord ends exactly at the chunk's committed
  // length; leading bytes (data region) are ignored when parsing backwards.
  ChunkFooter footer;
  footer.tablePrefix = "t";
  footer.entries.push_back(FooterEntry{.key = "key", .offset = 0, .size = 4096, .crc32 = 0xABCD, .tags = {}});

  std::vector<uint8_t> chunk(4096, 0x5A);  // simulated data region
  auto tail = serializeToBuf(footer);
  chunk.insert(chunk.end(), tail.begin(), tail.end());

  auto deserialized = ChunkFooter::deserializeFromTail(chunk.data(), chunk.size());
  ASSERT_TRUE(deserialized.hasValue());
  ASSERT_EQ(deserialized->entries.size(), 1u);
  EXPECT_EQ(deserialized->entries[0].key, "key");
}

TEST(BlobKvChunkFooter, WireSizeMatchesSerialization) {
  ChunkFooter footer;
  footer.tablePrefix = "prefix";
  footer.entries.push_back(FooterEntry{.key = "a", .offset = 0, .size = 1, .crc32 = 2, .tags = {{"x", "y"}}});
  footer.entries.push_back(FooterEntry{.key = "bb", .offset = 1, .size = 2, .crc32 = 3, .tags = {}});

  std::vector<uint8_t> buf(footer.wireSize() + 100);
  auto res = footer.serializeInto(buf.data(), buf.size());
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(*res, footer.wireSize());
}

TEST(BlobKvChunkFooter, SerializeBufferTooSmall) {
  ChunkFooter footer;
  footer.entries.push_back(FooterEntry{.key = "key", .offset = 0, .size = 10, .crc32 = 42, .tags = {}});

  std::vector<uint8_t> buf(footer.wireSize() - 1);
  auto res = footer.serializeInto(buf.data(), buf.size());
  EXPECT_TRUE(res.hasError());
}

TEST(BlobKvChunkFooter, CorruptedMagic) {
  ChunkFooter footer;
  footer.entries.push_back(FooterEntry{.key = "test", .offset = 0, .size = 10, .crc32 = 42, .tags = {}});

  auto buf = serializeToBuf(footer);

  // Corrupt the tail magic
  buf[buf.size() - 1] ^= 0xFF;

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  EXPECT_TRUE(deserialized.hasError());
}

TEST(BlobKvChunkFooter, CorruptedBodyCrc) {
  ChunkFooter footer;
  footer.entries.push_back(FooterEntry{.key = "test", .offset = 0, .size = 10, .crc32 = 42, .tags = {}});

  auto buf = serializeToBuf(footer);

  // Corrupt a body byte (changes body CRC but leaves trailer intact).
  buf[3] ^= 0xFF;

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  EXPECT_TRUE(deserialized.hasError());
}

TEST(BlobKvChunkFooter, ReservedTrailerFlagsRejected) {
  ChunkFooter footer;
  footer.entries.push_back(FooterEntry{.key = "test", .offset = 0, .size = 10, .crc32 = 42, .tags = {}});

  auto buf = serializeToBuf(footer);

  // Set reserved kHasPrevTail (flags u64 sits before version u16 + magic 8B).
  buf[buf.size() - sizeof(ChunkFooter::MAGIC) - 2 - 8] = 0x01;

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  EXPECT_TRUE(deserialized.hasError());
}

TEST(BlobKvChunkFooter, UnsupportedVersion) {
  ChunkFooter footer;
  footer.entries.push_back(FooterEntry{.key = "test", .offset = 0, .size = 10, .crc32 = 42, .tags = {}});

  auto buf = serializeToBuf(footer);

  // Bump the trailer version (u16 right before the magic) to an unknown value.
  buf[buf.size() - sizeof(ChunkFooter::MAGIC) - 2] = 0xFF;

  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  EXPECT_TRUE(deserialized.hasError());
}

TEST(BlobKvChunkFooter, BodyLenExceedsBuffer) {
  // A truncated read (fewer tail bytes than body_len claims) must fail
  // cleanly, not read out of bounds.
  ChunkFooter footer;
  footer.tablePrefix = "t";
  footer.entries.push_back(
      FooterEntry{.key = "some_longer_key_here", .offset = 0, .size = 10, .crc32 = 42, .tags = {}});

  auto buf = serializeToBuf(footer);
  // Drop leading body bytes: trailer stays valid but body_len now exceeds
  // the bytes available before the trailer.
  std::vector<uint8_t> truncated(buf.begin() + 10, buf.end());

  auto deserialized = ChunkFooter::deserializeFromTail(truncated.data(), truncated.size());
  EXPECT_TRUE(deserialized.hasError());
}

TEST(BlobKvChunkFooter, BufferTooSmall) {
  std::vector<uint8_t> buf(ChunkFooter::TRAILER_SIZE - 1, 0);
  auto deserialized = ChunkFooter::deserializeFromTail(buf.data(), buf.size());
  EXPECT_TRUE(deserialized.hasError());
}

}  // namespace
}  // namespace hf3fs::blob_kv
