#include <folly/CancellationToken.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <set>

#include "client/blobdir/Internal.h"
#include "client/fs/BlobScan.h"
#include "client/storage/StorageClientInMem.h"
#include "tests/GtestHelpers.h"
#include "tests/integration/FsBlobScanTestAccess.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::testing {
namespace {

using folly::coro::blockingWait;
using BlobDirectory = blobdir::BlobDirectory;
using client::fs::BlobScanTestAccess;
using storage::client::ListChunksOp;
using storage::client::ReadOptions;
using storage::client::StorageClientInMem;

class RecordingIndexStorage : public StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;

  CoTryTask<void> listChunks(std::span<ListChunksOp> ops,
                             const flat::UserInfo &user,
                             const ReadOptions &options = {},
                             std::vector<ListChunksOp *> *failed = nullptr) override {
    size_t budget = 0;
    for (const auto &op : ops) budget += op.chunkRange().maxNumChunkIdsToProcess;
    budgets.push_back(budget);
    lastUser = user;
    CO_RETURN_ON_ERROR(co_await StorageClientInMem::listChunks(ops, user, options, failed));
    for (const auto &op : ops) {
      for (const auto &meta : op.result.chunkMetaVec) returned.push_back(meta.chunkId);
    }
    if (afterList) CO_RETURN_ON_ERROR(afterList(ops));
    co_return Void{};
  }

  std::vector<size_t> budgets;
  std::vector<storage::ChunkId> returned;
  flat::UserInfo lastUser;
  std::function<Result<Void>(std::span<ListChunksOp>)> afterList;
};

class TestFsBlobScan : public ::testing::Test {
 protected:
  void put(storage::ChunkId id, flat::ChainId chain, uint64_t length = 1) {
    auto bytes = blobdir::detail::encodeIndex(blobdir::detail::makeIndex(length));
    auto io = storage_->createWriteIO(chain,
                                      id,
                                      0,
                                      bytes.size(),
                                      BlobDirectory::kIndexChunkSize,
                                      reinterpret_cast<uint8_t *>(bytes.data()),
                                      nullptr,
                                      storage::UpdateFlags::InlineChunk,
                                      {},
                                      blobdir::detail::generationTag(generation_));
    ASSERT_OK(blockingWait(storage_->write(io, user_)));
    ASSERT_OK(io.result.lengthInfo);
  }

  void putName(std::string_view name, flat::ChainId chain, uint64_t length = 1) {
    auto id = BlobDirectory::indexChunkId(directory_, name);
    ASSERT_OK(id);
    put(*id, chain, length);
  }

  test::FakeMgmtdClient mgmtd_{std::make_shared<flat::RoutingInfo>()};
  storage::client::StorageClient::Config config_;
  std::shared_ptr<RecordingIndexStorage> storage_ =
      std::make_shared<RecordingIndexStorage>(ClientId::random(), config_, *mgmtd_.asCommon());
  const flat::UserInfo user_{flat::Uid{10101}, flat::Gid{10102}};
  const meta::InodeId directory_{41};
  const Uuid generation_ = Uuid::random();
};

TEST_F(TestFsBlobScan, ReadsOnlyRequestedBatchesAndVisitsEachIndexOnce) {
  constexpr size_t count = 4 * 1024 + 3;
  std::set<std::string> expected;
  for (size_t i = 0; i < count; ++i) {
    auto name = "blob-" + std::to_string(i);
    expected.insert(name);
    putName(name, flat::ChainId{1 + uint32_t(i % 4)}, name.size());
  }
  put(BlobDirectory::commitMarkerChunkId(directory_, generation_), flat::ChainId{1});
  auto foreign = BlobDirectory::indexChunkId(meta::InodeId{42}, "foreign");
  ASSERT_OK(foreign);
  put(*foreign, flat::ChainId{1});
  auto data = BlobDirectory::dataChunkId(directory_, generation_, 0);
  ASSERT_OK(data);
  put(*data, flat::ChainId{1});

  auto scan = BlobScanTestAccess::create(
      storage_,
      user_,
      directory_,
      {flat::ChainId{1}, flat::ChainId{2}, flat::ChainId{3}, flat::ChainId{4}, flat::ChainId{1}, flat::ChainId{2}});
  ASSERT_ERROR(blockingWait(scan.next(0)), StatusCode::kInvalidArg);
  EXPECT_TRUE(storage_->budgets.empty());
  auto page = blockingWait(scan.next(3));
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 3);
  EXPECT_EQ(storage_->returned.size(), 3);
  std::set<std::string> found;
  size_t fullBatches = 0;
  for (size_t calls = 0;; ++calls) {
    ASSERT_LT(calls, count);
    for (const auto &entry : *page) {
      EXPECT_TRUE(found.insert(entry.name).second);
      EXPECT_EQ(entry.length, entry.name.size());
      EXPECT_EQ(entry.putUuid, generation_);
      EXPECT_EQ(entry.seq, 0u);
    }
    if (page->empty()) break;
    page = blockingWait(scan.next(100000));
    ASSERT_OK(page);
    EXPECT_LE(page->size(), 1024);
    if (page->size() == 1024) ++fullBatches;
  }
  EXPECT_EQ(fullBatches, 4);
  EXPECT_EQ(found, expected);
  EXPECT_EQ(storage_->returned.size(), count);
  EXPECT_EQ(std::set<storage::ChunkId>(storage_->returned.begin(), storage_->returned.end()).size(), count);
  for (auto budget : storage_->budgets) EXPECT_LE(budget, 1024);
  EXPECT_EQ(storage_->lastUser, user_);
  const auto calls = storage_->budgets.size();
  page = blockingWait(scan.next(3));
  ASSERT_OK(page);
  EXPECT_TRUE(page->empty());
  EXPECT_EQ(storage_->budgets.size(), calls);
}

TEST_F(TestFsBlobScan, ReturnsVersionedAttributes) {
  const flat::ChainId chain{1};
  const auto layout = meta::Layout::newChainList(4096, {flat::ChainId{2}});
  const auto timestamp = UtcTime::fromMicroseconds(12345);
  putName("v2", chain);
  storage_->afterList = [&](std::span<ListChunksOp> ops) -> Result<Void> {
    auto &meta = ops.front().result.chunkMetaVec.front();
    auto index = blobdir::detail::makeIndex(37, layout);
    index.formatVersion = BlobDirectory::kBlobFormatVersionedETag;
    index.mtimeUs = timestamp.toMicroseconds();
    meta.inlineData.assign(blobdir::detail::encodeIndex(index));
    meta.etag.inner.append("\x80\x01\x02\x03\x04\x05\x06\x07", 8);
    meta.timestamp = UtcTime::fromMicroseconds(54321);
    return Void{};
  };

  auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {chain});
  auto page = blockingWait(scan.next());
  ASSERT_OK(page);
  ASSERT_EQ(page->size(), 1);
  EXPECT_EQ(page->front().name, "v2");
  const auto attr = page->front().attr();
  EXPECT_EQ(attr.putUuid, generation_);
  EXPECT_EQ(attr.seq, 0x8001020304050607ULL);
  EXPECT_EQ(attr.length, 37);
  EXPECT_EQ(attr.dataLayout, layout);
  EXPECT_EQ(attr.timestamp, timestamp);
  EXPECT_TRUE(attr.hasPersistedMtime);
}

TEST_F(TestFsBlobScan, ChecksEveryPageIncludingEofWithoutConsumingDeniedEntries) {
  putName("a", flat::ChainId{1});
  putName("b", flat::ChainId{1});
  bool allowed = false;
  size_t checks = 0;
  auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {flat::ChainId{1}}, [&]() -> CoTryTask<void> {
    ++checks;
    if (!allowed) co_return makeError(MetaCode::kNoPermission);
    co_return Void{};
  });
  ASSERT_ERROR(blockingWait(scan.next(0)), StatusCode::kInvalidArg);
  EXPECT_EQ(checks, 0);
  ASSERT_ERROR(blockingWait(scan.next(1)), MetaCode::kNoPermission);
  EXPECT_TRUE(storage_->budgets.empty());

  allowed = true;
  auto first = blockingWait(scan.next(1));
  ASSERT_OK(first);
  ASSERT_EQ(first->size(), 1);
  EXPECT_EQ(first->front().name, "b");
  allowed = false;
  ASSERT_ERROR(blockingWait(scan.next(1)), MetaCode::kNoPermission);
  EXPECT_EQ(storage_->budgets.size(), 1);

  allowed = true;
  auto second = blockingWait(scan.next(1));
  ASSERT_OK(second);
  ASSERT_EQ(second->size(), 1);
  EXPECT_EQ(second->front().name, "a");
  allowed = false;
  ASSERT_ERROR(blockingWait(scan.next()), MetaCode::kNoPermission);
  EXPECT_EQ(storage_->budgets.size(), 2);
  allowed = true;
  auto eof = blockingWait(scan.next());
  ASSERT_OK(eof);
  EXPECT_TRUE(eof->empty());
  EXPECT_EQ(storage_->budgets.size(), 2);
  EXPECT_EQ(checks, 6);
}

TEST_F(TestFsBlobScan, RetainsStorageOwnerUntilScanIsDestroyed) {
  putName("a", flat::ChainId{1});
  std::weak_ptr<RecordingIndexStorage> weak = storage_;
  {
    auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {flat::ChainId{1}});
    storage_.reset();
    EXPECT_FALSE(weak.expired());
    auto page = blockingWait(scan.next());
    ASSERT_OK(page);
    ASSERT_EQ(page->size(), 1);
    EXPECT_EQ(page->front().name, "a");
  }
  EXPECT_TRUE(weak.expired());
}

TEST_F(TestFsBlobScan, ErrorsAndCancellationDoNotConsumeSuccessfulSiblings) {
  putName("a", flat::ChainId{1});
  putName("b", flat::ChainId{2});
  putName("c", flat::ChainId{3});
  for (int failure = 0; failure < 3; ++failure) {
    SCOPED_TRACE(failure);
    auto scan =
        BlobScanTestAccess::create(storage_, user_, directory_, {flat::ChainId{1}, flat::ChainId{2}, flat::ChainId{3}});
    storage_->afterList = [failure](std::span<ListChunksOp> ops) -> Result<Void> {
      if (failure == 0) {
        ops.back().result.statusCode = makeError(StatusCode::kIOError);
        return Void{};
      }
      if (failure == 1) return makeError(StatusCode::kIOError);
      throw folly::OperationCancelled();
    };
    if (failure == 2) {
      EXPECT_THROW(blockingWait(scan.next(3)), folly::OperationCancelled);
    } else {
      ASSERT_ERROR(blockingWait(scan.next(3)), StatusCode::kIOError);
    }
    storage_->afterList = {};
    auto retry = blockingWait(scan.next(3));
    ASSERT_OK(retry);
    std::set<std::string> names;
    for (const auto &entry : *retry) names.insert(entry.name);
    EXPECT_EQ(names, (std::set<std::string>{"a", "b", "c"}));
    auto eof = blockingWait(scan.next(3));
    ASSERT_OK(eof);
    EXPECT_TRUE(eof->empty());
  }
}

TEST_F(TestFsBlobScan, ValidatesFinalPagesAndRetriesCorruptRepliesWithoutAdvancing) {
  putName("a", flat::ChainId{1});
  putName("b", flat::ChainId{1});
  struct Corruption {
    const char *name;
    status_code_t code;
    std::function<void(storage::ListChunksResult &)> apply;
  };
  const std::vector<Corruption> corruptions{
      {"empty continuation",
       StorageClientCode::kFoundBug,
       [](auto &result) {
         result.moreChunksInRange = true;
         result.chunkMetaVec.clear();
       }},
      {"foreign directory",
       StorageClientCode::kFoundBug,
       [](auto &result) {
         result.chunkMetaVec.front().chunkId = *BlobDirectory::indexChunkId(meta::InodeId{42}, "foreign");
       }},
      {"duplicate id",
       StorageClientCode::kFoundBug,
       [](auto &result) { result.chunkMetaVec.back() = result.chunkMetaVec.front(); }},
      {"missing inline index",
       StatusCode::kDataCorruption,
       [](auto &result) { result.chunkMetaVec.back().inlineData.clear(); }},
      {"invalid name length",
       StatusCode::kDataCorruption,
       [](auto &result) {
         auto id = std::string(result.chunkMetaVec.front().chunkId.data());
         ++id[BlobDirectory::kIndexIdOverhead - 1];
         result.chunkMetaVec.front().chunkId = storage::ChunkId(id);
       }},
      {"invalid index record",
       StatusCode::kDataCorruption,
       [](auto &result) { result.chunkMetaVec.back().inlineData = "invalid"; }},
      {"oversized page",
       StorageClientCode::kFoundBug,
       [](auto &result) { result.chunkMetaVec.push_back(result.chunkMetaVec.front()); }},
  };
  for (const auto &corruption : corruptions) {
    SCOPED_TRACE(corruption.name);
    auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {flat::ChainId{1}});
    storage_->afterList = [&](std::span<ListChunksOp> ops) -> Result<Void> {
      EXPECT_FALSE(ops.front().result.moreChunksInRange);
      corruption.apply(ops.front().result);
      return Void{};
    };
    ASSERT_ERROR(blockingWait(scan.next(2)), corruption.code);
    // A persistent corrupt reply remains an error; retrying must not skip it.
    ASSERT_ERROR(blockingWait(scan.next(2)), corruption.code);
    storage_->afterList = {};
    auto retry = blockingWait(scan.next(2));
    ASSERT_OK(retry);
    ASSERT_EQ(retry->size(), 2);
    EXPECT_EQ((*retry)[0].name, "b");
    EXPECT_EQ((*retry)[1].name, "a");
    auto eof = blockingWait(scan.next(2));
    ASSERT_OK(eof);
    EXPECT_TRUE(eof->empty());
  }
}

TEST_F(TestFsBlobScan, RejectsRepeatedPageAndKeepsTheExclusiveCursor) {
  putName("a", flat::ChainId{1});
  putName("b", flat::ChainId{1});
  storage::ChunkMeta previous;
  storage_->afterList = [&](std::span<ListChunksOp> ops) -> Result<Void> {
    previous = ops.front().result.chunkMetaVec.front();
    return Void{};
  };
  auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {flat::ChainId{1}});
  auto first = blockingWait(scan.next(1));
  ASSERT_OK(first);
  ASSERT_EQ(first->size(), 1);
  EXPECT_EQ(first->front().name, "b");
  storage_->afterList = [&](std::span<ListChunksOp> ops) -> Result<Void> {
    ops.front().result.chunkMetaVec.front() = previous;
    return Void{};
  };
  ASSERT_ERROR(blockingWait(scan.next(1)), StorageClientCode::kFoundBug);
  storage_->afterList = {};
  auto retry = blockingWait(scan.next(1));
  ASSERT_OK(retry);
  ASSERT_EQ(retry->size(), 1);
  EXPECT_EQ(retry->front().name, "a");
}

TEST_F(TestFsBlobScan, PublicFactoryRejectsBackendsWithoutTheRawIndexClient) {
  putName("a", flat::ChainId{1});
  // Direct chain ids need no chain table; only the backend makes this layout unusable.
  const auto layout = meta::Layout::newChainList(4096, {flat::ChainId{1}});
  ASSERT_ERROR(client::fs::BlobScan::create(storage_, user_, directory_, layout), StatusCode::kNotSupported);
  EXPECT_TRUE(storage_->budgets.empty());
}

}  // namespace
}  // namespace hf3fs::testing
