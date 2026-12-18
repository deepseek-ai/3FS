#include <cstring>
#include <gtest/gtest.h>
#include <limits>

#include "client/blobdir/MutationGuard.h"
#include "client/storage/StorageClientImpl.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::blobdir {
namespace {
using detail::MutationChunkKind;
using storage::ChunkId;

TEST(BlobDirMutationGuard, ValidIdsAndRangeCarries) {
  Uuid last;
  std::memset(last.data, 0xff, sizeof(last.data));
  for (auto inode : {uint64_t(0), uint64_t(42), std::numeric_limits<uint64_t>::max()}) {
    const meta::InodeId dir(inode);
    auto index = BlobDirectory::indexChunkId(dir, "file");
    ASSERT_OK(index);
    ASSERT_OK(detail::validateMutationChunkId(*index, MutationChunkKind::Index, dir));
    for (const auto &uuid : {Uuid::zero(), last}) {
      auto data = BlobDirectory::dataChunkId(dir, uuid, 65535);
      ASSERT_OK(data);
      ASSERT_OK(detail::validateMutationChunkId(*data, MutationChunkKind::Data, dir));
      ASSERT_OK(detail::validateMutationChunkId(BlobDirectory::commitMarkerChunkId(dir, uuid),
                                                MutationChunkKind::CommitMarker,
                                                dir));
      ASSERT_OK(detail::validateMutationRange(BlobDirectory::generationRange(dir, uuid), dir));
    }
    for (const auto &range : BlobDirectory::dirRanges(dir)) {
      ASSERT_OK(detail::validateMutationRange(range, dir));
    }
  }
}

TEST(BlobDirMutationGuard, RejectForeignNamespacesAndMalformedIds) {
  const meta::InodeId dir(42);
  const auto data = *BlobDirectory::dataChunkId(dir, Uuid::zero(), 0);
  const auto index = *BlobDirectory::indexChunkId(dir, "a");
  const auto marker = BlobDirectory::commitMarkerChunkId(dir, Uuid::zero());
  for (const auto &[id, kind] : {std::pair(data, MutationChunkKind::Data),
                                 std::pair(index, MutationChunkKind::Index),
                                 std::pair(marker, MutationChunkKind::CommitMarker)}) {
    for (unsigned prefix = 0; prefix < 256; ++prefix) {
      auto bytes = id.data();
      if (prefix == uint8_t(bytes[0])) continue;
      bytes[0] = char(prefix);
      EXPECT_TRUE(detail::validateMutationChunkId(ChunkId(bytes), kind, meta::InodeId(42)).hasError());
    }
    for (unsigned subtype : {0u, 2u, 255u}) {
      auto bytes = id.data();
      bytes[1] = char(subtype);
      EXPECT_TRUE(detail::validateMutationChunkId(ChunkId(bytes), kind, meta::InodeId(42)).hasError());
    }
    for (size_t size = 0; size < id.data().size(); ++size) {
      EXPECT_TRUE(
          detail::validateMutationChunkId(ChunkId(id.data().substr(0, size)), kind, meta::InodeId(42)).hasError());
    }
    EXPECT_TRUE(detail::validateMutationChunkId(ChunkId(id.data() + "x"), kind, meta::InodeId(42)).hasError());
  }
  EXPECT_TRUE(detail::validateMutationChunkId(marker, MutationChunkKind::Index, meta::InodeId(42)).hasError());
  EXPECT_TRUE(detail::validateMutationChunkId(index, MutationChunkKind::CommitMarker, meta::InodeId(42)).hasError());
  auto invalidName = index.data();
  invalidName.back() = '/';
  EXPECT_TRUE(
      detail::validateMutationChunkId(ChunkId(invalidName), MutationChunkKind::Index, meta::InodeId(42)).hasError());
}

TEST(BlobDirMutationGuard, RejectDifferentInode) {
  const meta::InodeId expected(42), other(43);
  const auto uuid = Uuid::zero();
  EXPECT_TRUE(
      detail::validateMutationChunkId(*BlobDirectory::dataChunkId(other, uuid, 0), MutationChunkKind::Data, expected)
          .hasError());
  EXPECT_TRUE(
      detail::validateMutationChunkId(*BlobDirectory::indexChunkId(other, "file"), MutationChunkKind::Index, expected)
          .hasError());
  EXPECT_TRUE(detail::validateMutationChunkId(BlobDirectory::commitMarkerChunkId(other, uuid),
                                              MutationChunkKind::CommitMarker,
                                              expected)
                  .hasError());
  for (const auto &range : BlobDirectory::dirRanges(other)) {
    EXPECT_TRUE(detail::validateMutationRange(range, expected).hasError());
  }
  EXPECT_TRUE(detail::validateMutationRange(BlobDirectory::generationRange(other, uuid), expected).hasError());
}

TEST(BlobDirMutationGuard, RejectEscapingAndMalformedRanges) {
  for (const auto &range : BlobDirectory::dirRanges(meta::InodeId(42))) {
    EXPECT_TRUE(detail::validateMutationRange({range.first, range.first}, meta::InodeId(42)).hasError());
    EXPECT_TRUE(detail::validateMutationRange({range.second, range.first}, meta::InodeId(42)).hasError());
    EXPECT_TRUE(detail::validateMutationRange({range.first, range.second.incrementedAsBigEndian()}, meta::InodeId(42))
                    .hasError());
    auto begin = range.first.data();
    begin[1] = 0;  // ordinary files
    ChunkId foreign(begin);
    EXPECT_TRUE(
        detail::validateMutationRange({foreign, foreign.incrementedAsBigEndian()}, meta::InodeId(42)).hasError());
    EXPECT_TRUE(
        detail::validateMutationRange({range.first, ChunkId(range.second.data() + "x")}, meta::InodeId(42)).hasError());
  }
  auto data = BlobDirectory::dataRange(meta::InodeId(42));
  auto index = BlobDirectory::indexRange(meta::InodeId(42));
  EXPECT_TRUE(detail::validateMutationRange({data.first, index.second}, meta::InodeId(42)).hasError());
  for (size_t length : {0u, 1u, 2u, 9u, 11u, 25u, 27u, 28u}) {
    auto bytes = data.first.data();
    bytes.resize(length, 0);
    ChunkId begin(bytes);
    EXPECT_TRUE(detail::validateMutationRange({begin, begin.incrementedAsBigEndian()}, meta::InodeId(42)).hasError());
  }
}

class GuardStorage : public storage::client::StorageClientImpl {
 public:
  GuardStorage(const Config &config, client::ICommonMgmtdClient &mgmtd)
      : StorageClientImpl(ClientId::random(), config, mgmtd) {}
  size_t calls = 0;
  CoTryTask<void> write(storage::client::WriteIO &,
                        const flat::UserInfo &,
                        const storage::client::WriteOptions & = {}) override {
    ++calls;
    co_return makeError(StorageClientCode::kFoundBug);
  }
  CoTryTask<void> truncateChunks(std::span<storage::client::TruncateChunkOp>,
                                 const flat::UserInfo &,
                                 const storage::client::WriteOptions & = {},
                                 std::vector<storage::client::TruncateChunkOp *> * = nullptr) override {
    ++calls;
    co_return makeError(StorageClientCode::kFoundBug);
  }
  CoTryTask<void> removeChunks(std::span<storage::client::RemoveChunksOp>,
                               const flat::UserInfo &,
                               const storage::client::WriteOptions & = {},
                               std::vector<storage::client::RemoveChunksOp *> * = nullptr) override {
    ++calls;
    co_return makeError(StorageClientCode::kFoundBug);
  }
  CoTryTask<void> batchMultiUpdate(std::span<storage::client::MultiUpdateIO>,
                                   const flat::UserInfo &,
                                   const storage::client::WriteOptions & = {},
                                   std::vector<storage::client::MultiUpdateIO *> * = nullptr) override {
    ++calls;
    co_return makeError(StorageClientCode::kFoundBug);
  }
};
}  // namespace

struct MutationGuardTestAccess {
  static CoTask<void> check(BlobDirectory &dir, GuardStorage &storage) {
    const flat::ChainId chain(1);
    const meta::InodeId inode(42);
    const auto uuid = Uuid::zero();
    const auto validIndex = *BlobDirectory::indexChunkId(inode, "file");
    const auto validData = *BlobDirectory::dataChunkId(inode, uuid, 0);
    auto bytes = validData.data();
    bytes[1] = 0;  // looks like Data, but belongs to ordinary files
    const ChunkId foreign(bytes);
    uint8_t payload = 1;
    auto write = co_await dir.putDataChunk({}, inode, chain, foreign, 4096, &payload, 1, nullptr);
    CO_ASSERT_TRUE(write.hasError());
    CO_ASSERT_EQ(write.error().code(), StatusCode::kInvalidArg);
    auto remove = co_await dir.removeIndexRecord({}, inode, chain, foreign, {});
    CO_ASSERT_TRUE(remove.hasError());
    CO_ASSERT_EQ(remove.error().code(), StatusCode::kInvalidArg);
    auto index =
        co_await dir.putIndexRecord({}, inode, chain, foreign, uuid, 0, 1, std::nullopt, {}, nullptr, std::nullopt);
    CO_ASSERT_TRUE(index.hasError());
    CO_ASSERT_EQ(index.error().code(), StatusCode::kInvalidArg);
    auto marker =
        co_await dir.putIndexRecord({}, inode, chain, validIndex, uuid, 0, 1, std::nullopt, {}, nullptr, foreign);
    CO_ASSERT_TRUE(marker.hasError());
    CO_ASSERT_EQ(marker.error().code(), StatusCode::kInvalidArg);
    BlobDirectory::Chunk0Commit chunk0{foreign, 4096, 1, storage::client::IOBuffer(net::RDMABuf{})};
    auto combined =
        co_await dir.putIndexRecord({}, inode, chain, validIndex, uuid, 1, 1, std::nullopt, {}, &chunk0, std::nullopt);
    CO_ASSERT_TRUE(combined.hasError());
    CO_ASSERT_EQ(combined.error().code(), StatusCode::kInvalidArg);
    std::vector<storage::client::TruncateChunkOp> ops;
    ops.push_back(storage.createTruncateOp(chain, validData, 1, 4096, true));
    ops.push_back(storage.createTruncateOp(chain, foreign, 1, 4096, true));
    auto extend = co_await dir.extendChunks({}, inode, ops);
    CO_ASSERT_TRUE(extend.hasError());
    CO_ASSERT_EQ(extend.error().code(), StatusCode::kInvalidArg);
    auto range = BlobDirectory::dataRange(inode);
    range.second = range.second.incrementedAsBigEndian();
    auto sweep = co_await dir.removeRangeOnChains({}, inode, {chain}, range, 4);
    CO_ASSERT_TRUE(sweep.hasError());
    CO_ASSERT_EQ(sweep.error().code(), StatusCode::kInvalidArg);
    // Valid blob-directory ids are still rejected if they belong to another inode.
    const meta::InodeId other(43);
    const auto otherIndex = *BlobDirectory::indexChunkId(other, "file");
    const auto otherData = *BlobDirectory::dataChunkId(other, uuid, 0);
    const auto otherMarker = BlobDirectory::commitMarkerChunkId(other, uuid);
    auto wrongWrite = co_await dir.putDataChunk({}, inode, chain, otherData, 4096, &payload, 1, nullptr);
    CO_ASSERT_TRUE(wrongWrite.hasError());
    CO_ASSERT_EQ(wrongWrite.error().code(), StatusCode::kInvalidArg);
    auto wrongRemove = co_await dir.removeIndexRecord({}, inode, chain, otherIndex, {});
    CO_ASSERT_TRUE(wrongRemove.hasError());
    CO_ASSERT_EQ(wrongRemove.error().code(), StatusCode::kInvalidArg);
    auto wrongIndex =
        co_await dir.putIndexRecord({}, inode, chain, otherIndex, uuid, 0, 1, std::nullopt, {}, nullptr, std::nullopt);
    CO_ASSERT_TRUE(wrongIndex.hasError());
    CO_ASSERT_EQ(wrongIndex.error().code(), StatusCode::kInvalidArg);
    auto mixedMarker =
        co_await dir.putIndexRecord({}, inode, chain, validIndex, uuid, 0, 1, std::nullopt, {}, nullptr, otherMarker);
    CO_ASSERT_TRUE(mixedMarker.hasError());
    CO_ASSERT_EQ(mixedMarker.error().code(), StatusCode::kInvalidArg);
    BlobDirectory::Chunk0Commit otherChunk0{otherData, 4096, 1, storage::client::IOBuffer(net::RDMABuf{})};
    auto mixedData =
        co_await dir
            .putIndexRecord({}, inode, chain, validIndex, uuid, 1, 1, std::nullopt, {}, &otherChunk0, std::nullopt);
    CO_ASSERT_TRUE(mixedData.hasError());
    CO_ASSERT_EQ(mixedData.error().code(), StatusCode::kInvalidArg);
    ops.clear();
    ops.push_back(storage.createTruncateOp(chain, validData, 1, 4096, true));
    ops.push_back(storage.createTruncateOp(chain, otherData, 1, 4096, true));
    auto mixedExtend = co_await dir.extendChunks({}, inode, ops);
    CO_ASSERT_TRUE(mixedExtend.hasError());
    CO_ASSERT_EQ(mixedExtend.error().code(), StatusCode::kInvalidArg);
    for (const auto &otherRange : BlobDirectory::dirRanges(other)) {
      auto wrongSweep = co_await dir.removeRangeOnChains({}, inode, {chain}, otherRange, 4);
      CO_ASSERT_TRUE(wrongSweep.hasError());
      CO_ASSERT_EQ(wrongSweep.error().code(), StatusCode::kInvalidArg);
    }
    CO_ASSERT_EQ(storage.calls, 0);
  }
};

namespace {
class BlobDirMutationBoundary : public test::UnitTestFabric, public ::testing::Test {
 protected:
  BlobDirMutationBoundary()
      : UnitTestFabric(test::SystemSetupConfig{4096, 1, 1, 1, {folly::fs::temp_directory_path()}}) {}
};

TEST_F(BlobDirMutationBoundary, InvalidIdsNeverReachStorage) {
  net::test::SetupIB::SetUpTestSuite();
  ASSERT_TRUE(setUpStorageSystem());
  storage::client::StorageClient::Config config;
  auto storage = std::make_shared<GuardStorage>(config, *mgmtdForClient_);
  {
    BlobDirectory dir(storage);
    folly::coro::blockingWait(MutationGuardTestAccess::check(dir, *storage));
  }
  storage.reset();
  tearDownStorageSystem();
}
}  // namespace
}  // namespace hf3fs::blobdir
