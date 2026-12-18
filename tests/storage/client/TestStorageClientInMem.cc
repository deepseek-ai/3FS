#include <folly/experimental/coro/BlockingWait.h>
#include <limits>
#include <string>
#include <vector>

#include "client/storage/StorageClientInMem.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

class TestStorageClientInMem : public ::testing::Test {
 protected:
  void writeChunk(const ChunkId &id) {
    std::vector<uint8_t> data{'a'};
    auto io = client_.createWriteIO(ChainId{1}, id, 0, data.size(), kChunkSize, data.data(), nullptr);
    ASSERT_OK(folly::coro::blockingWait(client_.write(io, {})));
    ASSERT_OK(io.result.lengthInfo);
  }

  IOResult write(std::vector<uint8_t> data,
                 UpdateFlags flags,
                 const ETag &expectedTag,
                 const ETag &desiredTag,
                 uint32_t offset = 0) {
    auto io = client_.createWriteIO(ChainId{1},
                                    ChunkId{1, 1},
                                    offset,
                                    data.size(),
                                    kChunkSize,
                                    data.data(),
                                    nullptr,
                                    flags,
                                    expectedTag,
                                    desiredTag);
    auto result = folly::coro::blockingWait(client_.write(io, {}));
    EXPECT_TRUE(result) << result.error().describe();
    return io.result;
  }

  void expectChunk(const std::vector<uint8_t> &data, const ETag &tag, uint32_t version, bool inlineChunk) {
    auto io = client_.createReadIO(ChainId{1}, ChunkId{1, 1}, 0, kChunkSize, nullptr, nullptr);
    ASSERT_OK(folly::coro::blockingWait(client_.read(io, {})));
    ASSERT_OK(io.result.lengthInfo);
    EXPECT_EQ(*io.result.lengthInfo, data.size());
    EXPECT_EQ(io.result.chunkTotalLen, data.size());
    EXPECT_EQ(io.result.allocatedBuf.data, data);
    EXPECT_EQ(io.result.etag, tag);
    EXPECT_EQ(io.result.commitVer, ChunkVer{version});
    EXPECT_EQ(io.result.updateVer, ChunkVer{version});

    auto op = client_.createListChunksOp(ChainId{1}, ChunkId{1, 1}, ChunkId{1, 2}, 1);
    ASSERT_OK(folly::coro::blockingWait(client_.listChunks({&op, 1}, {})));
    ASSERT_OK(op.result.statusCode);
    ASSERT_EQ(op.result.chunkMetaVec.size(), 1);
    const auto &meta = op.result.chunkMetaVec.front();
    EXPECT_EQ(meta.length, data.size());
    EXPECT_EQ(meta.etag, tag);
    EXPECT_EQ(meta.updateVer, ChunkVer{version});
    EXPECT_EQ(std::string(meta.inlineData), inlineChunk ? std::string(data.begin(), data.end()) : std::string{});
  }

  static constexpr uint32_t kChunkSize = 8192;
  test::FakeMgmtdClient mgmtd_{std::make_shared<flat::RoutingInfo>()};
  StorageClient::Config config_;
  StorageClientInMem client_{ClientId::random(), config_, *mgmtd_.asCommon()};
};

TEST_F(TestStorageClientInMem, ConditionalInlineConversions) {
  const std::vector<uint8_t> initial(64, 'a');
  const std::vector<uint8_t> inlined(16, 'b');
  const std::vector<uint8_t> shortened(1, 'c');
  const std::vector<uint8_t> external(8, 'd');
  ASSERT_OK(write(initial, UpdateFlags{}, "", "initial").lengthInfo);
  expectChunk(initial, "initial", 1, false);

  auto mismatch = write(inlined, UpdateFlags::InlineChunk, "stale", "inline");
  ASSERT_ERROR(mismatch.lengthInfo, StorageClientCode::kChunkETagMismatch);
  EXPECT_EQ(mismatch.etag, ETag{"initial"});
  expectChunk(initial, "initial", 1, false);

  auto exists = write(inlined, UpdateFlags::InlineChunk | UpdateFlags::FailIfExists, "initial", "inline");
  ASSERT_ERROR(exists.lengthInfo, StorageClientCode::kChunkAlreadyExists);
  EXPECT_EQ(exists.etag, ETag{"initial"});
  expectChunk(initial, "initial", 1, false);

  ASSERT_OK(write(inlined, UpdateFlags::InlineChunk, "initial", "inline").lengthInfo);
  expectChunk(inlined, "inline", 2, true);
  ASSERT_OK(write(shortened, UpdateFlags::InlineChunk, "inline", "short").lengthInfo);
  expectChunk(shortened, "short", 3, true);

  // An ordinary overwrite must not silently change storage form or retain stale inline data.
  ASSERT_ERROR(write(external, UpdateFlags{}, "short", "external").lengthInfo, StorageClientCode::kInvalidArg);
  expectChunk(shortened, "short", 3, true);
  mismatch = write(external, UpdateFlags::PutChunk, "stale", "external", 3);
  ASSERT_ERROR(mismatch.lengthInfo, StorageClientCode::kChunkETagMismatch);
  EXPECT_EQ(mismatch.etag, ETag{"short"});
  expectChunk(shortened, "short", 3, true);

  ASSERT_OK(write(external, UpdateFlags::PutChunk, "short", "external", 3).lengthInfo);
  auto expected = std::vector<uint8_t>(3, 0);
  expected.insert(expected.end(), external.begin(), external.end());
  expectChunk(expected, "external", 4, false);
}

TEST_F(TestStorageClientInMem, InvalidInlineWritesPreserveExistingChunk) {
  const std::vector<uint8_t> initial(64, 'a');
  ASSERT_OK(write(initial, UpdateFlags{}, "", "initial").lengthInfo);

  ASSERT_ERROR(write({}, UpdateFlags::InlineChunk, "initial", "invalid").lengthInfo, StorageClientCode::kInvalidArg);
  expectChunk(initial, "initial", 1, false);
  ASSERT_ERROR(write({'b'}, UpdateFlags::InlineChunk, "initial", "invalid", 1).lengthInfo,
               StorageClientCode::kInvalidArg);
  expectChunk(initial, "initial", 1, false);
  ASSERT_ERROR(write(std::vector<uint8_t>(4097, 'b'), UpdateFlags::InlineChunk, "initial", "invalid").lengthInfo,
               StorageClientCode::kInvalidArg);
  expectChunk(initial, "initial", 1, false);
  ASSERT_ERROR(
      write({'b'}, UpdateFlags::PutChunk, "initial", "invalid", std::numeric_limits<uint32_t>::max()).lengthInfo,
      StorageClientCode::kInvalidArg);
  expectChunk(initial, "initial", 1, false);

  // CAS validation precedes inline shape validation, just as it does in the chunk engine.
  auto mismatch = write({}, UpdateFlags::InlineChunk, "stale", "invalid");
  ASSERT_ERROR(mismatch.lengthInfo, StorageClientCode::kChunkETagMismatch);
  EXPECT_EQ(mismatch.etag, ETag{"initial"});
  expectChunk(initial, "initial", 1, false);

  const std::vector<uint8_t> maximum(4096, 'b');
  ASSERT_OK(write(maximum, UpdateFlags::InlineChunk, "initial", "maximum").lengthInfo);
  expectChunk(maximum, "maximum", 2, true);
  ASSERT_OK(write({}, UpdateFlags::PutChunk, "maximum", "empty").lengthInfo);
  expectChunk({}, "empty", 3, false);
}

TEST_F(TestStorageClientInMem, InvalidInlineWritesDoNotCreateChunk) {
  ASSERT_ERROR(write({}, UpdateFlags::InlineChunk, "", "invalid").lengthInfo, StorageClientCode::kInvalidArg);
  ASSERT_ERROR(write({'b'}, UpdateFlags::InlineChunk, "", "invalid", 1).lengthInfo, StorageClientCode::kInvalidArg);
  ASSERT_ERROR(write(std::vector<uint8_t>(4097, 'b'), UpdateFlags::InlineChunk, "", "invalid").lengthInfo,
               StorageClientCode::kInvalidArg);
  auto io = client_.createReadIO(ChainId{1}, ChunkId{1, 1}, 0, kChunkSize, nullptr, nullptr);
  ASSERT_OK(folly::coro::blockingWait(client_.read(io, {})));
  ASSERT_ERROR(io.result.lengthInfo, StorageClientCode::kChunkNotFound);

  ASSERT_OK(write({'a'}, UpdateFlags::InlineChunk | UpdateFlags::FailIfExists, "", "created").lengthInfo);
  expectChunk({'a'}, "created", 1, true);
}

TEST_F(TestStorageClientInMem, OrderedRangesPaginateAndRemovePrefixKeys) {
  const std::vector<ChunkId> expected{ChunkId(std::string("\x80", 1)),
                                      ChunkId(std::string("\x80\0", 2)),
                                      ChunkId(std::string("\x80\0\0", 3)),
                                      ChunkId(std::string("\x80\x01", 2)),
                                      ChunkId(std::string("\x80\xff", 2)),
                                      ChunkId(std::string("\x81", 1)),
                                      ChunkId(std::string("\xff", 1)),
                                      ChunkId(std::string("\xff\0", 2))};
  for (const auto &id : expected) ASSERT_NO_FATAL_FAILURE(writeChunk(id));
  const auto end = ChunkId(std::string("\xff\x01", 2));

  std::vector<ChunkId> actual;
  ChunkIdRange range{expected.front(), end, 2};
  for (size_t page = 0; page < expected.size(); ++page) {
    auto op = client_.createListChunksOp(ChainId{1}, range.begin, range.end, range.maxNumChunkIdsToProcess);
    ASSERT_OK(folly::coro::blockingWait(client_.listChunks({&op, 1}, {})));
    ASSERT_OK(op.result.statusCode);
    ASSERT_FALSE(op.result.chunkMetaVec.empty());
    for (const auto &meta : op.result.chunkMetaVec) actual.push_back(meta.chunkId);
    EXPECT_EQ(op.result.moreChunksInRange, actual.size() < expected.size());
    if (!op.result.moreChunksInRange) break;
    range.advancePast(op.result.chunkMetaVec.back().chunkId);
  }
  EXPECT_EQ(actual, expected);

  // Removing more than the in-memory query batch size must advance the lower bound,
  // including through IDs that are prefixes of subsequent IDs.
  auto remove = client_.createRemoveOp(ChainId{1}, expected.front(), end, expected.size());
  ASSERT_OK(folly::coro::blockingWait(client_.removeChunks({&remove, 1}, {})));
  ASSERT_OK(remove.result.statusCode);
  EXPECT_EQ(remove.result.numChunksRemoved, expected.size());
  EXPECT_FALSE(remove.result.moreChunksInRange);
  auto list = client_.createListChunksOp(ChainId{1}, expected.front(), end, 1);
  ASSERT_OK(folly::coro::blockingWait(client_.listChunks({&list, 1}, {})));
  ASSERT_OK(list.result.statusCode);
  EXPECT_TRUE(list.result.chunkMetaVec.empty());
}

TEST_F(TestStorageClientInMem, OrderedQueryLastRequiresExactPointAndRejectsMixedRanges) {
  const auto id = ChunkId(std::string("\x80", 1));
  const auto child = id.rangeEndForCurrentChunk();
  const auto end = ChunkId(std::string("\x81", 1));
  ASSERT_NO_FATAL_FAILURE(writeChunk(id));
  ASSERT_NO_FATAL_FAILURE(writeChunk(child));

  auto query = client_.createQueryOp(ChainId{1}, id, end);
  ASSERT_OK(folly::coro::blockingWait(client_.queryLastChunk({&query, 1}, {})));
  ASSERT_ERROR(query.result.statusCode, StorageClientCode::kInvalidArg);

  auto point = client_.createQueryOp(ChainId{1}, id, child);
  ASSERT_OK(folly::coro::blockingWait(client_.queryLastChunk({&point, 1}, {})));
  ASSERT_OK(point.result.statusCode);
  EXPECT_EQ(point.result.lastChunkId, id);
  EXPECT_EQ(point.result.totalNumChunks, 1);
  EXPECT_FALSE(point.result.moreChunksInRange);

  auto empty = client_.createQueryOp(ChainId{1}, id, id);
  ASSERT_OK(folly::coro::blockingWait(client_.queryLastChunk({&empty, 1}, {})));
  ASSERT_OK(empty.result.statusCode);
  EXPECT_EQ(empty.result.totalNumChunks, 0);

  const auto legacy = ChunkId(std::string("a"));
  ASSERT_NO_FATAL_FAILURE(writeChunk(legacy));
  auto mixed = client_.createListChunksOp(ChainId{1}, legacy, end, 10);
  ASSERT_OK(folly::coro::blockingWait(client_.listChunks({&mixed, 1}, {})));
  ASSERT_ERROR(mixed.result.statusCode, StorageClientCode::kInvalidArg);
  auto remove = client_.createRemoveOp(ChainId{1}, legacy, end, 10);
  ASSERT_OK(folly::coro::blockingWait(client_.removeChunks({&remove, 1}, {})));
  ASSERT_ERROR(remove.result.statusCode, StorageClientCode::kInvalidArg);
  EXPECT_EQ(remove.result.numChunksRemoved, 0);

  auto low = client_.createListChunksOp(ChainId{1}, legacy, id, 10);
  ASSERT_OK(folly::coro::blockingWait(client_.listChunks({&low, 1}, {})));
  ASSERT_OK(low.result.statusCode);
  ASSERT_EQ(low.result.chunkMetaVec.size(), 1);
  EXPECT_EQ(low.result.chunkMetaVec.front().chunkId, legacy);
}

}  // namespace
}  // namespace hf3fs::storage::client
