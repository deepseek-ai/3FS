#include <gtest/gtest.h>

#include "client/blob_kv/BlobKVTypes.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvBlobId, RoundTripAndEcDerivation) {
  const auto table = Uuid::random();
  const auto uuid = Uuid::random();
  const auto id = makeBlobId(table, uuid);
  EXPECT_EQ(id.data().size(), 34u);
  EXPECT_TRUE(storage::client::blob::isBlobId(id));
  auto parsed = parseBlobKvBlobId(id);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->table, table);
  EXPECT_EQ(parsed->uuid, uuid);

  for (auto type : {storage::client::blob::ChunkType::MetaChunk,
                    storage::client::blob::ChunkType::GcChunk,
                    storage::client::blob::ChunkType::ECFragmentChunk}) {
    auto derived = storage::client::blob::getChunkId(id, type);
    EXPECT_FALSE(parseBlobKvBlobId(derived));
    EXPECT_EQ(storage::client::blob::getBlobId(derived), id);
  }
}

TEST(BlobKvChunkId, EmptyAndBinaryKeys) {
  const auto table = Uuid::random();
  for (const auto &key : {std::string{}, std::string("a\0b", 3), std::string(kMaxKeyLen, '\xff')}) {
    auto id = makeMetaChunkId(table, key);
    auto [parsedTable, parsedKey] = parseMetaChunkId(id);
    EXPECT_EQ(parsedTable, table);
    EXPECT_EQ(parsedKey, key);
    EXPECT_EQ(DecodeFixed16(id.data().data() + 1 + kTableIdSize), key.size());
  }
  const auto uuid = Uuid::random();
  auto pending = makePendingChunkId(table, uuid);
  auto parsed = parsePendingChunkId(pending);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->first, table);
  EXPECT_EQ(parsed->second, uuid);
}

TEST(BlobKvChunkId, ParseRejectsMalformedIds) {
  const auto table = Uuid::random();
  const auto uuid = Uuid::random();
  const auto check = [](const ChunkId &id, auto parse, size_t tableOffset) {
    for (const auto &bytes : {std::string{}, id.data().substr(0, id.data().size() - 1), id.data() + "x"}) {
      EXPECT_FALSE(parse(ChunkId(bytes)));
    }
    auto bytes = id.data();
    bytes[0] = '\xff';
    EXPECT_FALSE(parse(ChunkId(bytes)));
    bytes = id.data();
    bytes.replace(tableOffset, kTableIdSize, kTableIdSize, '\0');
    EXPECT_FALSE(parse(ChunkId(bytes)));
  };
  check(makeBlobId(table, uuid), parseBlobKvBlobId, 2);
  check(makePendingChunkId(table, uuid), parsePendingChunkId, 1);
  auto blob = makeBlobId(table, uuid).data();
  blob[1] = '\xff';
  EXPECT_FALSE(parseBlobKvBlobId(ChunkId(blob)));
}

TEST(BlobKvChunkId, TableRangesAreIsolated) {
  for (const auto &table : {Uuid::random(), Uuid::max()}) {
    const auto other = Uuid::random();
    const auto uuid = Uuid::max();
    const auto check = [](const auto &range, const ChunkId &inside, const ChunkId &outside) {
      EXPECT_GE(inside, range.first);
      EXPECT_LT(inside, range.second);
      EXPECT_FALSE(outside >= range.first && outside < range.second);
    };
    check(metaChunkRangeForTable(table), makeMetaChunkId(table, ""), makeMetaChunkId(other, ""));
    check(pendingChunkRangeForTable(table), makePendingChunkId(table, uuid), makePendingChunkId(other, uuid));
    check(blobIdRangeForTable(table), makeBlobId(table, uuid), makeBlobId(other, uuid));
  }
}

}  // namespace
}  // namespace hf3fs::blob_kv
