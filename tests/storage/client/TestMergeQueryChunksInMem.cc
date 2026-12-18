#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <string>
#include <vector>

#include "client/storage/StorageClientInMem.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

class TestMergeQueryChunksInMem : public ::testing::Test {
 protected:
  ChunkId id(std::string_view suffix = {}) const {
    std::string key(1, static_cast<char>(0x80));
    key.append(suffix);
    return ChunkId(key);
  }

  ChunkIdRange range(uint32_t limit = 100) const {
    return {id(), ChunkId(std::string(1, static_cast<char>(0x81))), limit};
  }

  void put(ChainId chain, const ChunkId &chunk, const ETag &tag) {
    std::vector<uint8_t> data(tag.begin(), tag.end());
    auto io =
        client_
            .createWriteIO(chain, chunk, 0, data.size(), 8192, data.data(), nullptr, UpdateFlags::InlineChunk, "", tag);
    ASSERT_OK(folly::coro::blockingWait(client_.write(io, {})));
    ASSERT_OK(io.result.lengthInfo);
  }

  Result<MergeQueryChunksRsp> query(const ChunkIdRange &queryRange) {
    return folly::coro::blockingWait(client_.mergeQueryChunks(chains_, queryRange, {}));
  }

  const std::array<ChainId, 3> chains_{ChainId{3}, ChainId{1}, ChainId{2}};
  test::FakeMgmtdClient mgmtd_{std::make_shared<flat::RoutingInfo>()};
  StorageClient::Config config_;
  StorageClientInMem client_{ClientId::random(), config_, *mgmtd_.asCommon()};
};

TEST_F(TestMergeQueryChunksInMem, OrdersTiesBySourceAndPreservesMetadata) {
  ASSERT_NO_FATAL_FAILURE(put(chains_[1], id("b"), "last"));
  ASSERT_NO_FATAL_FAILURE(put(chains_[2], id("a"), "third-tie"));
  ASSERT_NO_FATAL_FAILURE(put(chains_[1], id("a"), "second-tie"));
  ASSERT_NO_FATAL_FAILURE(put(chains_[0], id("a"), "first-tie"));
  ASSERT_NO_FATAL_FAILURE(put(chains_[2], id(std::string_view("a\0", 2)), "extension"));
  ASSERT_NO_FATAL_FAILURE(put(ChainId{4}, id(), "other-chain"));
  ASSERT_NO_FATAL_FAILURE(put(chains_[0], range().end, "exclusive-end"));

  const std::array expectedChains{chains_[0], chains_[1], chains_[2], chains_[2], chains_[1]};
  const std::array expectedIds{id("a"), id("a"), id("a"), id(std::string_view("a\0", 2)), id("b")};
  const std::array<ETag, 5> expectedTags{"first-tie", "second-tie", "third-tie", "extension", "last"};
  for (auto limit : {2u, 3u, 5u, 100u}) {
    auto result = query(range(limit));
    ASSERT_OK(result);
    ASSERT_EQ(result->chunks.size(), std::min<size_t>(limit, expectedChains.size()));
    for (size_t i = 0; i < result->chunks.size(); ++i) {
      const auto &chunk = result->chunks[i];
      EXPECT_EQ(chunk.chainId, expectedChains[i]);
      EXPECT_EQ(chunk.chunkMeta.chunkId, expectedIds[i]);
      EXPECT_EQ(chunk.chunkMeta.etag, expectedTags[i]);
      EXPECT_EQ(chunk.chunkMeta.length, expectedTags[i].size());
      EXPECT_EQ(std::string(chunk.chunkMeta.inlineData), std::string(expectedTags[i]));
      EXPECT_EQ(chunk.chunkMeta.updateVer, ChunkVer{1});
      EXPECT_EQ(chunk.chunkMeta.commitVer, ChunkVer{1});
    }
  }
  auto point = query({id("a"), id("a").rangeEndForCurrentChunk(), 100});
  ASSERT_OK(point);
  ASSERT_EQ(point->chunks.size(), 3);
  for (const auto &chunk : point->chunks) EXPECT_EQ(chunk.chunkMeta.chunkId, id("a"));
}

TEST_F(TestMergeQueryChunksInMem, ValidatesBoundsAndAllChainsBeforeReturningEmpty) {
  for (const auto &invalid : {ChunkIdRange{{}, id(), 0},
                              ChunkIdRange{id(), {}, 0},
                              ChunkIdRange{ChunkId(std::string("a")), id(), 0},
                              ChunkIdRange{id(), ChunkId(std::string("z")), 0}}) {
    ASSERT_ERROR(query(invalid), StorageClientCode::kInvalidArg);
    ASSERT_ERROR(folly::coro::blockingWait(client_.mergeQueryChunks({}, invalid, {})), StorageClientCode::kInvalidArg);
  }
  const std::array duplicate{chains_[0], chains_[0]};
  ASSERT_ERROR(folly::coro::blockingWait(client_.mergeQueryChunks(duplicate, range(0), {})),
               StorageClientCode::kInvalidArg);
  for (const auto &empty : {range(0), ChunkIdRange{id("z"), id("a"), 10}, ChunkIdRange{id("a"), id("a"), 10}}) {
    auto result = query(empty);
    ASSERT_OK(result);
    EXPECT_TRUE(result->chunks.empty());
    folly::coro::blockingWait(client_.injectErrorOnChain(chains_.back(), makeError(StorageCode::kTargetOffline)));
    ASSERT_ERROR(query(empty), StorageClientCode::kTargetOffline);
    folly::coro::blockingWait(client_.injectErrorOnChain(chains_.back(), Void{}));
  }
  auto empty = folly::coro::blockingWait(client_.mergeQueryChunks({}, range(), {}));
  ASSERT_OK(empty);
  EXPECT_TRUE(empty->chunks.empty());

  ASSERT_NO_FATAL_FAILURE(put(chains_[0], id("a"), "valid-first-source"));
  folly::coro::blockingWait(client_.injectErrorOnChain(chains_.back(), makeError(StorageCode::kTargetOffline)));
  ASSERT_ERROR(query(range(1)), StorageClientCode::kTargetOffline);
}

}  // namespace
}  // namespace hf3fs::storage::client
