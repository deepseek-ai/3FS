#include <folly/CancellationToken.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>

#include "client/blobdir/Internal.h"
#include "client/fs/BlobScan.h"
#include "client/storage/StorageClientInMem.h"
#include "tests/GtestHelpers.h"
#include "tests/integration/FsBlobScanTestAccess.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::testing {
namespace {

using client::fs::BlobScan;
using client::fs::BlobScanTestAccess;
using folly::coro::blockingWait;
using storage::client::ListChunksOp;
using storage::client::ReadOptions;
using storage::client::StorageClientInMem;

class PausingIndexStorage : public StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;

  CoTryTask<void> listChunks(std::span<ListChunksOp> ops,
                             const flat::UserInfo &user,
                             const ReadOptions &options = {},
                             std::vector<ListChunksOp *> *failed = nullptr) override {
    if (beforeList) CO_RETURN_ON_ERROR(co_await beforeList());
    co_return co_await StorageClientInMem::listChunks(ops, user, options, failed);
  }

  BlobScan::Check beforeList;
};

class TestFsBlobScanGuards : public ::testing::Test {
 protected:
  void SetUp() override {
    for (const auto *name : {"a", "b"}) {
      auto id = blobdir::BlobDirectory::indexChunkId(directory_, name);
      ASSERT_OK(id);
      auto bytes = blobdir::detail::encodeIndex(blobdir::detail::makeIndex(1));
      auto io = storage_->createWriteIO(chain_,
                                        *id,
                                        0,
                                        bytes.size(),
                                        blobdir::BlobDirectory::kIndexChunkSize,
                                        reinterpret_cast<uint8_t *>(bytes.data()),
                                        nullptr,
                                        storage::UpdateFlags::InlineChunk,
                                        {},
                                        blobdir::detail::generationTag(Uuid::random()));
      ASSERT_OK(blockingWait(storage_->write(io, user_)));
      ASSERT_OK(io.result.lengthInfo);
    }
  }

  test::FakeMgmtdClient mgmtd_{std::make_shared<flat::RoutingInfo>()};
  storage::client::StorageClient::Config config_;
  std::shared_ptr<PausingIndexStorage> storage_ =
      std::make_shared<PausingIndexStorage>(ClientId::random(), config_, *mgmtd_.asCommon());
  const flat::UserInfo user_{flat::Uid{10101}, flat::Gid{10102}};
  const meta::InodeId directory_{41};
  const flat::ChainId chain_{1};
};

TEST_F(TestFsBlobScanGuards, MovedFromFailsAndDestinationRetainsCursorAndCheck) {
  size_t checks = 0;
  auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {chain_}, [&]() -> CoTryTask<void> {
    ++checks;
    co_return Void{};
  });
  auto first = blockingWait(scan.next(1));
  ASSERT_OK(first);
  ASSERT_EQ(first->size(), 1);
  EXPECT_EQ(first->front().name, "b");

  BlobScan moved(std::move(scan));
  ASSERT_ERROR(blockingWait(scan.next()), StatusCode::kInvalidArg);
  EXPECT_EQ(checks, 1);
  auto second = blockingWait(moved.next(1));
  ASSERT_OK(second);
  ASSERT_EQ(second->size(), 1);
  EXPECT_EQ(second->front().name, "a");
  auto eof = blockingWait(moved.next());
  ASSERT_OK(eof);
  EXPECT_TRUE(eof->empty());
  EXPECT_EQ(checks, 3);
}

TEST_F(TestFsBlobScanGuards, RejectsOverlappingCallsDuringCheckAndStorageWithoutConsumingEntries) {
  for (bool pauseCheck : {true, false}) {
    SCOPED_TRACE(pauseCheck);
    folly::ManualExecutor executor;
    folly::coro::Baton resume;
    size_t checks = 0;
    size_t lists = 0;
    auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {chain_}, [&]() -> CoTryTask<void> {
      ++checks;
      if (pauseCheck) co_await resume;
      co_return Void{};
    });
    storage_->beforeList = [&]() -> CoTryTask<void> {
      ++lists;
      if (!pauseCheck) co_await resume;
      co_return Void{};
    };

    auto first = scan.next(1).scheduleOn(&executor).start();
    executor.drain();
    EXPECT_FALSE(first.isReady());
    auto overlapping = scan.next(1).scheduleOn(&executor).start();
    executor.drain();
    EXPECT_TRUE(overlapping.isReady());
    EXPECT_EQ(checks, 1);
    EXPECT_EQ(lists, pauseCheck ? 0 : 1);
    // Release both tasks even if the guard regresses, so failure cannot hang.
    resume.post();
    executor.drain();
    auto page = std::move(first).get();
    auto rejected = std::move(overlapping).get();
    storage_->beforeList = {};
    ASSERT_OK(page);
    ASSERT_EQ(page->size(), 1);
    EXPECT_EQ(page->front().name, "b");
    ASSERT_ERROR(rejected, StatusCode::kInvalidArg);

    auto second = blockingWait(scan.next(1));
    ASSERT_OK(second);
    ASSERT_EQ(second->size(), 1);
    EXPECT_EQ(second->front().name, "a");
    auto eof = blockingWait(scan.next());
    ASSERT_OK(eof);
    EXPECT_TRUE(eof->empty());
  }
}

TEST_F(TestFsBlobScanGuards, CheckErrorsAndCancellationReleaseBusyGuard) {
  for (bool cancel : {false, true}) {
    SCOPED_TRACE(cancel);
    bool fail = true;
    auto scan = BlobScanTestAccess::create(storage_, user_, directory_, {chain_}, [&]() -> CoTryTask<void> {
      if (fail) {
        if (cancel) throw folly::OperationCancelled();
        co_return makeError(MetaCode::kNoPermission);
      }
      co_return Void{};
    });
    if (cancel) {
      EXPECT_THROW(blockingWait(scan.next()), folly::OperationCancelled);
    } else {
      ASSERT_ERROR(blockingWait(scan.next()), MetaCode::kNoPermission);
    }
    fail = false;
    auto page = blockingWait(scan.next());
    ASSERT_OK(page);
    ASSERT_EQ(page->size(), 2);
  }
}

}  // namespace
}  // namespace hf3fs::testing
