#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <vector>

#include "client/storage/StorageClientInMem.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/serde/Serde.h"
#include "meta/service/MockMeta.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/UntrackedTestTransaction.h"

namespace hf3fs::meta::server {
namespace {

class QueryCountingStorage : public storage::client::StorageClientInMem {
 public:
  using StorageClientInMem::StorageClientInMem;

  CoTryTask<void> queryLastChunk(std::span<storage::client::QueryLastChunkOp> ops,
                                 const UserInfo &user,
                                 const storage::client::ReadOptions &options,
                                 std::vector<storage::client::QueryLastChunkOp *> *failed) override {
    ++queries;
    co_return co_await StorageClientInMem::queryLastChunk(ops, user, options, failed);
  }

  std::atomic<size_t> queries{0};
};

class TestTruncateSyncHint : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_otrunc_completion_hint(true);
    engine_ = std::make_shared<tests::UntrackedTestMemKVEngine>();
    storageConfig_.set_implementation_type(storage::client::StorageClient::ImplementationType::InMem);
    mgmtd_ = hf3fs::tests::FakeMgmtdClient::create({{flat::ChainTableId(1), 128, 1}}, 1, 1);
    storage_ = std::make_shared<QueryCountingStorage>(ClientId::random(), storageConfig_, *mgmtd_);
    folly::coro::blockingWait([&]() -> CoTask<void> {
      auto meta = co_await MockMeta::create(config_, engine_, mgmtd_, storage_);
      CO_ASSERT_OK(meta);
      meta_ = std::move(*meta);
      meta_->start(exec_);
    }());
  }

  void TearDown() override { meta_.reset(); }

  CoTryTask<meta::Inode> createFile(uint64_t length, Permission perm = Permission(0644)) {
    auto created = co_await meta_->getOperator().create(
        {{}, PathAt(fmt::format("truncate-hint-{}", nextName_++)), {}, O_EXCL, perm});
    CO_RETURN_ON_ERROR(created);
    auto synced =
        co_await meta_->getOperator().sync({{}, created->stat.id, true, {}, {}, false, VersionedLength{length, 0}});
    CO_RETURN_ON_ERROR(synced);
    co_return synced->stat;
  }

  SyncReq truncateRequest(const meta::Inode &inode, uint64_t length) {
    SyncReq req({}, inode.id, true, {}, {}, true);
    req.truncateHint = VersionedLength{length, inode.asFile().truncateVer};
    return req;
  }

  CoTryTask<meta::Inode> runBatch(InodeId inode, std::vector<SyncReq> syncs, std::vector<CloseReq> closes = {}) {
    BatchedOp batch(meta_->getStore(), inode);
    std::vector<std::unique_ptr<BatchedOp::Waiter<SyncReq, SyncRsp>>> syncWaiters;
    std::vector<std::unique_ptr<BatchedOp::Waiter<CloseReq, CloseRsp>>> closeWaiters;
    for (auto &req : syncs) {
      syncWaiters.push_back(std::make_unique<BatchedOp::Waiter<SyncReq, SyncRsp>>(req));
      batch.add(*syncWaiters.back());
    }
    for (auto &req : closes) {
      closeWaiters.push_back(std::make_unique<BatchedOp::Waiter<CloseReq, CloseRsp>>(req));
      batch.add(*closeWaiters.back());
    }
    auto txn = engine_->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_RETURN_ON_ERROR(result);
    CO_RETURN_ON_ERROR(co_await txn->commit());
    co_return static_cast<const meta::Inode &>(*result);
  }

  SessionInfo newSession() { return SessionInfo(mgmtd_->getOneActiveClient(), Uuid::random()); }

  CoTryTask<void> storeSession(InodeId inode, SessionInfo session) {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await FileSession::create(inode, session).store(*txn));
    co_return co_await txn->commit();
  }

  CoTryTask<OpenRsp> openFile(InodeId inode, SessionInfo session, int flags = O_RDWR) {
    OpenReq req({}, inode, session, flags);
    req.client = session.client;
    co_return co_await meta_->getOperator().open(req);
  }

  CoTryTask<void> writeData(const meta::Inode &inode, uint64_t length) {
    auto chunk = inode.asFile().getChunkId(inode.id, 0);
    CO_RETURN_ON_ERROR(chunk);
    auto chain = inode.asFile().getChainId(inode, 0, *mgmtd_->getRoutingInfo()->raw());
    CO_RETURN_ON_ERROR(chain);
    std::vector<uint8_t> data(length, 0x5a);
    auto write = storage_->createWriteIO(storage::ChainId(*chain),
                                         storage::ChunkId(chunk->pack()),
                                         0,
                                         length,
                                         inode.asFile().layout.chunkSize,
                                         data.data(),
                                         nullptr);
    CO_RETURN_ON_ERROR(co_await storage_->write(write, {}));
    CO_RETURN_ON_ERROR(write.result.lengthInfo);
    co_return Void{};
  }

  SyncReq openTruncateRequest(const meta::Inode &inode, ClientId client, std::optional<Uuid> token = std::nullopt) {
    auto req = truncateRequest(inode, 0);
    req.client = client;
    req.exclusiveWriteToken = token;
    return req;
  }

  Config config_;
  storage::client::StorageClient::Config storageConfig_;
  CPUExecutorGroup exec_{2, "TestTruncateSyncHint"};
  std::shared_ptr<kv::MemKVEngine> engine_;
  std::shared_ptr<hf3fs::tests::FakeMgmtdClient> mgmtd_;
  std::shared_ptr<QueryCountingStorage> storage_;
  std::unique_ptr<MockMeta> meta_;
  size_t nextName_ = 0;
};

TEST_F(TestTruncateSyncHint, NonShrinkingHintsAvoidQueriesAndAdvanceVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto target : {1024u, 2048u}) {
      auto inode = co_await createFile(1024);
      CO_ASSERT_OK(inode);
      storage_->queries = 0;
      auto result = co_await runBatch(inode->id, {truncateRequest(*inode, target)});
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{target, 1}));
      CO_ASSERT_EQ(storage_->queries.load(), 0);
    }
  }());
}

TEST_F(TestTruncateSyncHint, ShrinkMissingStaleAndDisabledHintsQueryStorage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (int mode = 0; mode < 4; ++mode) {
      auto inode = co_await createFile(1024);
      CO_ASSERT_OK(inode);
      auto req = truncateRequest(*inode, 2048);
      if (mode == 0) req.truncateHint->length = 512;
      if (mode == 1) req.truncateHint.reset();
      if (mode == 2) req.truncateHint->truncateVer = 1;
      config_.set_ingore_length_hint(mode == 3);
      storage_->queries = 0;
      auto result = co_await runBatch(inode->id, {req});
      CO_ASSERT_OK(result);
      // The fixture has metadata lengths but no storage data: fallback must see 0.
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
      CO_ASSERT_EQ(storage_->queries.load(), 1);
      config_.set_ingore_length_hint(false);
    }
  }());
}

TEST_F(TestTruncateSyncHint, OlderVersionAfterCompletedTruncateQueriesStorage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(1024);
    CO_ASSERT_OK(inode);
    auto stale = truncateRequest(*inode, 2048);
    CO_ASSERT_OK(co_await runBatch(inode->id, {truncateRequest(*inode, 1024)}));
    storage_->queries = 0;
    auto result = co_await runBatch(inode->id, {stale});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 2}));
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

TEST_F(TestTruncateSyncHint, MixedBatchesRequireAllWriteHintsToBeCovered) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (int mode = 0; mode < 5; ++mode) {
      auto inode = co_await createFile(1024);
      CO_ASSERT_OK(inode);
      std::vector<SyncReq> syncs{truncateRequest(*inode, 2048)};
      std::vector<CloseReq> closes;
      if (mode < 3) {
        SyncReq write({}, inode->id, true, {}, {}, false);
        if (mode != 2) write.lengthHint = VersionedLength{mode == 0 ? 2048u : 4096u, 0};
        syncs.push_back(write);
      } else if (mode == 3) {
        syncs.push_back(truncateRequest(*inode, 2048));
      } else {
        closes.emplace_back(UserInfo{},
                            inode->id,
                            SessionInfo(ClientId::random(), Uuid::random()),
                            true,
                            std::nullopt,
                            std::nullopt);
      }
      storage_->queries = 0;
      auto result = co_await runBatch(inode->id, syncs, closes);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->asFile().length, mode == 0 ? 2048 : 0);
      CO_ASSERT_EQ(storage_->queries.load(), mode == 0 ? 0 : 1);
    }
  }());
}

TEST_F(TestTruncateSyncHint, CommittedRetryDoesNotAdvanceVersionAgain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(1024);
    CO_ASSERT_OK(inode);
    BatchedOp batch(meta_->getStore(), inode->id);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(truncateRequest(*inode, 2048));
    batch.add(waiter);
    storage_->queries = 0;
    auto txn = engine_->createReadWriteTransaction();
    auto first = co_await batch.run(*txn);
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(co_await txn->commit());
    batch.retry(Status(TransactionCode::kMaybeCommitted));
    auto retry = engine_->createReadWriteTransaction();
    auto result = co_await batch.run(*retry);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{2048, 1}));
    CO_ASSERT_OK(co_await retry->commit());
    CO_ASSERT_EQ(storage_->queries.load(), 0);
  }());
}

TEST_F(TestTruncateSyncHint, WriteHintIsRecomputedOnUncommittedRetry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Cover both a growing hint and one already covered by the initial length.
    for (auto hintLength : {512u, 2048u}) {
      auto inode = co_await createFile(1024);
      CO_ASSERT_OK(inode);
      BatchedOp batch(meta_->getStore(), inode->id);
      BatchedOp::Waiter<SyncReq, SyncRsp> waiter(
          SyncReq({}, inode->id, true, {}, {}, false, VersionedLength{hintLength, 0}));
      batch.add(waiter);
      storage_->queries = 0;
      auto txn = engine_->createReadWriteTransaction();
      auto first = co_await batch.run(*txn);
      CO_ASSERT_OK(first);
      CO_ASSERT_EQ(first->asFile().length, std::max(1024u, hintLength));
      CO_ASSERT_EQ(storage_->queries.load(), 0);
      CO_ASSERT_OK(co_await txn->cancel());
      batch.retry(Status(TransactionCode::kConflict));
      config_.set_ingore_length_hint(true);
      auto retry = engine_->createReadWriteTransaction();
      auto result = co_await batch.run(*retry);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
      CO_ASSERT_EQ(storage_->queries.load(), 1);
      CO_ASSERT_OK(co_await retry->commit());
      config_.set_ingore_length_hint(false);
    }
  }());
}

TEST_F(TestTruncateSyncHint, StorageQueryIsReusedAcrossUncommittedRetries) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool truncated : {false, true}) {
      auto inode = co_await createFile(1024);
      CO_ASSERT_OK(inode);
      BatchedOp batch(meta_->getStore(), inode->id);
      BatchedOp::Waiter<SyncReq, SyncRsp> waiter(SyncReq({}, inode->id, true, {}, {}, truncated));
      batch.add(waiter);
      storage_->queries = 0;
      auto txn = engine_->createReadWriteTransaction();
      auto first = co_await batch.run(*txn);
      CO_ASSERT_OK(first);
      CO_ASSERT_EQ(first->asFile().getVersionedLength(), (VersionedLength{0, 1}));
      CO_ASSERT_OK(co_await txn->cancel());
      batch.retry(Status(TransactionCode::kConflict));
      auto retry = engine_->createReadWriteTransaction();
      auto result = co_await batch.run(*retry);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
      CO_ASSERT_EQ(storage_->queries.load(), 1);
      CO_ASSERT_OK(co_await retry->commit());
    }
  }());
}

TEST_F(TestTruncateSyncHint, QueriedLengthRetryDoesNotDependOnSessionMembership) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto other = newSession();
    CO_AWAIT_ASSERT_OK(storeSession(inode->id, owner));
    CO_AWAIT_ASSERT_OK(storeSession(inode->id, other));
    BatchedOp batch(meta_->getStore(), inode->id);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(openTruncateRequest(*inode, owner.client));
    batch.add(waiter);
    storage_->queries = 0;
    auto txn = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await batch.run(*txn));
    CO_ASSERT_EQ(storage_->queries.load(), 1);
    CO_ASSERT_OK(co_await txn->cancel());

    auto remove = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await FileSession::create(inode->id, other).remove(*remove));
    CO_ASSERT_OK(co_await remove->commit());
    batch.retry(Status(TransactionCode::kConflict));
    auto retry = engine_->createReadWriteTransaction();
    auto result = co_await batch.run(*retry);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
    // Reusing an observed storage length does not require a session range read.
    // This concurrent open must not introduce an unnecessary retry conflict.
    CO_AWAIT_ASSERT_OK(storeSession(inode->id, newSession()));
    CO_ASSERT_OK(co_await retry->commit());
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

TEST_F(TestTruncateSyncHint, OpenCredentialAllowsZeroLengthWithoutQuery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto session = newSession();
    auto opened = co_await openFile(inode->id, session, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
    storage_->queries = 0;
    auto result =
        co_await runBatch(inode->id, {openTruncateRequest(*inode, session.client, opened->exclusiveWriteToken)});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
    CO_ASSERT_EQ(storage_->queries.load(), 0);
    // The credential outlives its completion; only another writer or a close ends it.
    CO_ASSERT_EQ(result->asFile().exclusiveWriteToken, opened->exclusiveWriteToken);
  }());
}

TEST_F(TestTruncateSyncHint, MissingWrongStaleAndDisabledCredentialsQueryStorage) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (auto length : {0u, 8192u}) {
      for (int mode = 0; mode < 7; ++mode) {
        SCOPED_TRACE(fmt::format("length={}, mode={}", length, mode));
        auto inode = co_await createFile(length);
        CO_ASSERT_OK(inode);
        auto session = newSession();
        auto opened = co_await openFile(inode->id, session, O_RDWR | O_TRUNC);
        CO_ASSERT_OK(opened);
        CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
        auto req = openTruncateRequest(*inode, session.client, opened->exclusiveWriteToken);
        if (mode == 0) req.exclusiveWriteToken.reset();
        if (mode == 1) req.exclusiveWriteToken = Uuid::random();
        // A matching nonce does not replace checking the sole session's client.
        if (mode == 2) req.client = ClientId::random();
        if (mode == 3) req.truncateHint->truncateVer = 1;
        if (mode == 4) config_.set_otrunc_completion_hint(false);
        // Retain the nonce to exercise the final session cardinality check.
        if (mode == 5) CO_AWAIT_ASSERT_OK(storeSession(inode->id, newSession()));
        if (mode == 6) config_.set_ingore_length_hint(true);
        storage_->queries = 0;
        auto result = co_await runBatch(inode->id, {req});
        CO_ASSERT_OK(result);
        CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
        CO_ASSERT_EQ(storage_->queries.load(), 1);
        config_.set_otrunc_completion_hint(true);
        config_.set_ingore_length_hint(false);
      }
    }
  }());
}

TEST_F(TestTruncateSyncHint, ClosingAnotherWriterInBatchDoesNotHideIt) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto other = newSession();
    CO_AWAIT_ASSERT_OK(storeSession(inode->id, owner));
    CO_AWAIT_ASSERT_OK(storeSession(inode->id, other));
    CloseReq close({}, inode->id, other, false, {}, {});
    storage_->queries = 0;
    auto result = co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client)}, {close});
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
    auto txn = engine_->createReadonlyTransaction();
    auto sessions = co_await FileSession::list(*txn, inode->id, true);
    CO_ASSERT_OK(sessions);
    CO_ASSERT_EQ(sessions->size(), 1);
    CO_ASSERT_EQ(sessions->front().sessionId, owner.session);
  }());
}

TEST_F(TestTruncateSyncHint, ConcurrentSessionConflictsAndInvalidatesCachedDecision) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
    BatchedOp batch(meta_->getStore(), inode->id);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken));
    batch.add(waiter);
    storage_->queries = 0;
    auto txn = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await batch.run(*txn));
    CO_ASSERT_EQ(storage_->queries.load(), 0);
    CO_ASSERT_OK(co_await openFile(inode->id, newSession()));
    CO_ASSERT_ERROR(co_await txn->commit(), TransactionCode::kConflict);
    batch.retry(Status(TransactionCode::kConflict));
    auto retry = engine_->createReadWriteTransaction();
    auto result = co_await batch.run(*retry);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
    CO_ASSERT_OK(co_await retry->commit());
    CO_ASSERT_EQ(result->asFile().truncateVer, 1);
  }());
}

TEST_F(TestTruncateSyncHint, CommittedZeroLengthRetryToleratesLaterWriter) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
    BatchedOp batch(meta_->getStore(), inode->id);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken));
    batch.add(waiter);
    storage_->queries = 0;
    auto txn = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await batch.run(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_OK(co_await openFile(inode->id, newSession()));
    batch.retry(Status(TransactionCode::kMaybeCommitted));
    auto retry = engine_->createReadWriteTransaction();
    auto result = co_await batch.run(*retry);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{0, 1}));
    CO_ASSERT_EQ(storage_->queries.load(), 0);
    CO_ASSERT_OK(co_await retry->commit());
  }());
}

TEST_F(TestTruncateSyncHint, ClosedWriterDataSurvivesDelayedTruncateCompletion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool writerExisted : {false, true}) {
      SCOPED_TRACE(writerExisted);
      auto inode = co_await createFile(8192);
      CO_ASSERT_OK(inode);
      auto owner = newSession();
      auto writer = newSession();
      if (writerExisted) CO_ASSERT_OK(co_await openFile(inode->id, writer));
      auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(opened);
      CO_ASSERT_EQ(opened->exclusiveWriteToken.has_value(), !writerExisted);
      auto delayed = openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken);
      // Empty storage models the successful data truncate. Another writer then
      // writes and closes before the owner's completion reaches the meta server.
      if (!writerExisted) CO_ASSERT_OK(co_await openFile(inode->id, writer));
      constexpr uint64_t length = 16384;
      CO_AWAIT_ASSERT_OK(writeData(*inode, length));
      CloseReq close({}, inode->id, writer, true, {}, {});
      close.lengthHint = VersionedLength{length, inode->asFile().truncateVer};
      auto closed = co_await runBatch(inode->id, {}, {close});
      CO_ASSERT_OK(closed);
      CO_ASSERT_EQ(closed->asFile().length, length);
      auto txn = engine_->createReadonlyTransaction();
      auto sessions = co_await FileSession::list(*txn, inode->id, true);
      CO_ASSERT_OK(sessions);
      CO_ASSERT_EQ(sessions->size(), 1);
      CO_ASSERT_EQ(sessions->front().sessionId, owner.session);

      storage_->queries = 0;
      auto completed = co_await runBatch(inode->id, {delayed});
      CO_ASSERT_OK(completed);
      CO_ASSERT_EQ(completed->asFile().getVersionedLength(), (VersionedLength{length, 1}));
      CO_ASSERT_EQ(storage_->queries.load(), 1);
    }
  }());
}

TEST_F(TestTruncateSyncHint, HardLinkAliasesInOneCreateBatchCannotGrantCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    CO_ASSERT_OK(co_await meta_->getOperator().hardLink({{}, inode->id, PathAt("truncate-alias"), AtFlags(0)}));
    CO_ASSERT_OK(co_await meta_->getOperator().hardLink({{}, inode->id, PathAt("write-alias"), AtFlags(0)}));
    auto owner = newSession();
    auto writer = newSession();
    CreateReq truncating({}, PathAt(InodeId::root(), "truncate-alias"), owner, O_RDWR | O_TRUNC, Permission(0644));
    truncating.client = owner.client;
    CreateReq writing({}, PathAt(InodeId::root(), "write-alias"), writer, O_RDWR, Permission(0644));
    writing.client = writer.client;
    BatchedOp batch(meta_->getStore(), InodeId::root());
    BatchedOp::Waiter<CreateReq, CreateRsp> truncateWaiter(truncating);
    BatchedOp::Waiter<CreateReq, CreateRsp> writeWaiter(writing);
    batch.add(truncateWaiter);
    batch.add(writeWaiter);
    auto txn = engine_->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    auto opened = truncateWaiter.getResult();
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    CO_ASSERT_FALSE(opened->exclusiveWriteToken.has_value());
    CO_ASSERT_OK(writeWaiter.getResult());
    auto current = co_await meta_->getOperator().stat({{}, inode->id, AtFlags(0)});
    CO_ASSERT_OK(current);
    CO_ASSERT_FALSE(current->stat.asFile().exclusiveWriteToken.has_value());

    constexpr uint64_t length = 16384;
    CO_AWAIT_ASSERT_OK(writeData(*inode, length));
    CloseReq close({}, inode->id, writer, true, {}, {});
    close.lengthHint = VersionedLength{length, inode->asFile().truncateVer};
    CO_ASSERT_OK(co_await runBatch(inode->id, {}, {close}));
    storage_->queries = 0;
    auto completed =
        co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken)});
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(completed->asFile().getVersionedLength(), (VersionedLength{length, 1}));
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

TEST_F(TestTruncateSyncHint, ReadOnlyOpenPreservesPendingCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
    CO_ASSERT_OK(co_await meta_->getOperator().open({{}, inode->id, {}, O_RDONLY}));
    storage_->queries = 0;
    auto completed =
        co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken)});
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(completed->asFile().length, 0);
    CO_ASSERT_EQ(storage_->queries.load(), 0);
  }());
}

TEST_F(TestTruncateSyncHint, WriteOpenAndTruncateEstablishmentConflictInBothOrders) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool writerFirst : {false, true}) {
      SCOPED_TRACE(writerFirst);
      auto inode = co_await createFile(8192);
      CO_ASSERT_OK(inode);
      auto owner = newSession();
      auto writer = newSession();
      OpenReq pending({}, inode->id, writerFirst ? writer : owner, writerFirst ? O_RDWR : O_RDWR | O_TRUNC);
      pending.client = pending.session->client;
      auto operation = meta_->getStore().open(pending);
      auto txn = engine_->createReadWriteTransaction();
      auto first = co_await operation->run(*txn);
      CO_ASSERT_OK(first);
      CO_ASSERT_EQ(first->exclusiveWriteToken.has_value(), !writerFirst);
      auto concurrent =
          co_await openFile(inode->id, writerFirst ? owner : writer, writerFirst ? O_RDWR | O_TRUNC : O_RDWR);
      CO_ASSERT_OK(concurrent);
      CO_ASSERT_EQ(concurrent->exclusiveWriteToken.has_value(), writerFirst);
      // The first writer has not committed a session yet. Its inode read must
      // nevertheless conflict when the O_TRUNC credential commits first.
      CO_ASSERT_ERROR(co_await txn->commit(), TransactionCode::kConflict);
      operation->retry(Status(TransactionCode::kConflict));
      auto retry = engine_->createReadWriteTransaction();
      auto retried = co_await operation->run(*retry);
      CO_ASSERT_OK(retried);
      CO_ASSERT_FALSE(retried->exclusiveWriteToken.has_value());
      CO_ASSERT_OK(co_await retry->commit());
    }
  }());
}

TEST_F(TestTruncateSyncHint, ClosedConcurrentWriterStillInvalidatesCompletionRetry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto writer = newSession();
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
    BatchedOp batch(meta_->getStore(), inode->id);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken));
    batch.add(waiter);
    storage_->queries = 0;
    auto txn = engine_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await batch.run(*txn));
    CO_ASSERT_EQ(storage_->queries.load(), 0);
    CO_ASSERT_OK(co_await openFile(inode->id, writer));
    CO_ASSERT_OK(co_await runBatch(inode->id, {}, {CloseReq({}, inode->id, writer, false, {}, {})}));
    CO_ASSERT_ERROR(co_await txn->commit(), TransactionCode::kConflict);
    batch.retry(Status(TransactionCode::kConflict));
    auto retry = engine_->createReadWriteTransaction();
    auto completed = co_await batch.run(*retry);
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
    CO_ASSERT_OK(co_await retry->commit());
  }());
}

TEST_F(TestTruncateSyncHint, RepeatedOpenCannotReuseEarlierToken) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool closeOwner : {false, true}) {
      SCOPED_TRACE(closeOwner);
      auto inode = co_await createFile(8192);
      CO_ASSERT_OK(inode);
      auto owner = newSession();
      auto first = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(first);
      CO_ASSERT_TRUE(first->exclusiveWriteToken.has_value());
      auto stale = openTruncateRequest(*inode, owner.client, first->exclusiveWriteToken);
      if (closeOwner) {
        CO_ASSERT_OK(co_await runBatch(inode->id, {}, {CloseReq({}, inode->id, owner, false, {}, {})}));
      }
      // Reusing the same session with a new request must never refresh the old
      // token. An existing session conservatively disables the new fast path.
      auto second = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(second);
      CO_ASSERT_EQ(second->exclusiveWriteToken.has_value(), closeOwner);
      CO_ASSERT_NE(second->exclusiveWriteToken, first->exclusiveWriteToken);
      storage_->queries = 0;
      auto completed = co_await runBatch(inode->id, {stale});
      CO_ASSERT_OK(completed);
      CO_ASSERT_EQ(storage_->queries.load(), 1);
      // Falling back for the old token must not revoke the new open's token.
      CO_ASSERT_EQ(completed->asFile().exclusiveWriteToken, second->exclusiveWriteToken);
    }
  }());
}

TEST_F(TestTruncateSyncHint, ClosingAnEarlierSessionConservativelyClearsCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto earlier = newSession();
    auto owner = newSession();
    CO_ASSERT_OK(co_await openFile(inode->id, earlier));
    CloseReq delayedClose({}, inode->id, earlier, false, {}, {});
    CO_ASSERT_OK(co_await runBatch(inode->id, {}, {delayedClose}));
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());

    // A delayed duplicate close for another session cannot identify the nonce
    // owner, so it invalidates the proof without removing the live owner.
    storage_->queries = 0;
    auto closed = co_await runBatch(inode->id, {}, {delayedClose});
    CO_ASSERT_OK(closed);
    CO_ASSERT_FALSE(closed->asFile().exclusiveWriteToken.has_value());
    CO_ASSERT_EQ(storage_->queries.load(), 0);
    auto txn = engine_->createReadonlyTransaction();
    auto sessions = co_await FileSession::list(*txn, inode->id, true);
    CO_ASSERT_OK(sessions);
    CO_ASSERT_EQ(sessions->size(), 1);
    CO_ASSERT_EQ(sessions->front().sessionId, owner.session);
    auto completed =
        co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken)});
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

TEST_F(TestTruncateSyncHint, ClosedOrPrunedOwnerCannotUseCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (bool prune : {false, true}) {
      SCOPED_TRACE(prune);
      auto inode = co_await createFile(8192);
      CO_ASSERT_OK(inode);
      auto owner = newSession();
      auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(opened);
      CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
      if (prune) {
        // A prune may remove a session directly without updating the inode.
        // Its leftover marker cannot stand in for a live owner session.
        auto txn = engine_->createReadWriteTransaction();
        CO_AWAIT_ASSERT_OK(FileSession::create(inode->id, owner).remove(*txn));
        CO_ASSERT_OK(co_await txn->commit());
      } else {
        auto closed = co_await runBatch(inode->id, {}, {CloseReq({}, inode->id, owner, false, {}, {})});
        CO_ASSERT_OK(closed);
        CO_ASSERT_FALSE(closed->asFile().exclusiveWriteToken.has_value());
      }
      storage_->queries = 0;
      auto completed =
          co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken)});
      CO_ASSERT_OK(completed);
      CO_ASSERT_EQ(storage_->queries.load(), 1);
    }
  }());
}

TEST_F(TestTruncateSyncHint, DisabledWriterStillInvalidatesAnExistingCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto writer = newSession();
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
    config_.set_otrunc_completion_hint(false);
    auto other = co_await openFile(inode->id, writer);
    CO_ASSERT_OK(other);
    CO_ASSERT_FALSE(other->stat.asFile().exclusiveWriteToken.has_value());
    CO_ASSERT_OK(co_await runBatch(inode->id, {}, {CloseReq({}, inode->id, writer, false, {}, {})}));
    config_.set_otrunc_completion_hint(true);
    storage_->queries = 0;
    auto completed =
        co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken)});
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

TEST_F(TestTruncateSyncHint, DisabledFeatureDoesNotMintCredentials) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config_.set_otrunc_completion_hint(false);
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto owner = newSession();
    auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_FALSE(opened->exclusiveWriteToken.has_value());
    CO_ASSERT_FALSE(opened->stat.asFile().exclusiveWriteToken.has_value());
    storage_->queries = 0;
    auto completed = co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client)});
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

class TestSessionlessWrite : public TestTruncateSyncHint {
 protected:
  CoTryTask<OpenRsp> openSessionless(InodeId inode, int flags = O_RDWR) {
    OpenReq req({}, inode, std::nullopt, flags);
    co_return co_await meta_->getOperator().open(req);
  }

  CoTryTask<size_t> sessionCount(InodeId inode) {
    auto txn = engine_->createReadonlyTransaction();
    auto sessions = co_await FileSession::list(*txn, inode, true);
    CO_RETURN_ON_ERROR(sessions);
    co_return sessions->size();
  }
};

TEST_F(TestSessionlessWrite, WritableOpenAndCreateWithoutSessionRequireTheSwitch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    CreateReq create({}, PathAt("sessionless-new"), std::nullopt, O_RDWR | O_CREAT | O_EXCL, Permission(0644));
    config_.set_allow_sessionless_write_open(false);
    auto denied = co_await openSessionless(inode->id);
    CO_ASSERT_ERROR(denied, StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta_->getOperator().create(create), StatusCode::kNotSupported);

    config_.set_allow_sessionless_write_open(true);
    auto opened = co_await openSessionless(inode->id, O_WRONLY | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->needTruncate);
    CO_ASSERT_FALSE(opened->exclusiveWriteToken.has_value());
    auto count = co_await sessionCount(inode->id);
    CO_ASSERT_OK(count);
    CO_ASSERT_EQ(*count, 0);

    auto created = co_await meta_->getOperator().create(create);
    CO_ASSERT_OK(created);
    count = co_await sessionCount(created->stat.id);
    CO_ASSERT_OK(count);
    CO_ASSERT_EQ(*count, 0);
  }());
}

TEST_F(TestSessionlessWrite, CloseUpdatesAtimeWithLengthChangeOrAfterThreshold) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config_.set_allow_sessionless_write_open(true);
    auto inode = co_await createFile(8192);
    CO_ASSERT_OK(inode);
    auto atime = UtcTime::fromMicroseconds(UtcClock::now().toMicroseconds() + 60000000).castGranularity(1_s);
    CloseReq close({}, inode->id, std::nullopt, false, atime, {});
    close.sessionlessWrite = true;
    auto clean = co_await meta_->getOperator().close(close);
    CO_ASSERT_OK(clean);
    CO_ASSERT_EQ(clean->stat.atime, inode->atime);

    CloseReq publish({}, inode->id, std::nullopt, true, atime, {});
    publish.sessionlessWrite = true;
    publish.lengthHint = VersionedLength{16384, inode->asFile().truncateVer};
    auto changed = co_await meta_->getOperator().close(publish);
    CO_ASSERT_OK(changed);
    CO_ASSERT_EQ(changed->stat.asFile().getVersionedLength(), *publish.lengthHint);
    CO_ASSERT_EQ(changed->stat.atime, atime);

    auto past = UtcTime::fromMicroseconds(1000000);
    auto aged = co_await meta_->getOperator().setAttr(SetAttrReq::utimes({}, inode->id, AtFlags(), past, {}));
    CO_ASSERT_OK(aged);
    CO_ASSERT_EQ(aged->stat.atime, past);
    CloseReq refresh({}, inode->id, std::nullopt, false, atime, {});
    refresh.sessionlessWrite = true;
    auto refreshed = co_await meta_->getOperator().close(refresh);
    CO_ASSERT_OK(refreshed);
    CO_ASSERT_EQ(refreshed->stat.atime, atime);
    CO_ASSERT_EQ(refreshed->stat.mtime, aged->stat.mtime);
    CO_ASSERT_EQ(refreshed->stat.asFile().getVersionedLength(), aged->stat.asFile().getVersionedLength());
    auto count = co_await sessionCount(inode->id);
    CO_ASSERT_OK(count);
    CO_ASSERT_EQ(*count, 0);
  }());
}

TEST_F(TestSessionlessWrite, SessionlessOpenRevokesAnExistingCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config_.set_allow_sessionless_write_open(true);
    for (bool viaCreate : {false, true}) {
      SCOPED_TRACE(viaCreate);
      auto inode = co_await createFile(8192);
      CO_ASSERT_OK(inode);
      auto owner = newSession();
      auto opened = co_await openFile(inode->id, owner, O_RDWR | O_TRUNC);
      CO_ASSERT_OK(opened);
      CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());
      if (viaCreate) {
        auto name = fmt::format("truncate-hint-{}", nextName_ - 1);
        auto other =
            co_await meta_->getOperator().create({{}, PathAt(name), std::nullopt, O_RDWR | O_CREAT, Permission(0644)});
        CO_ASSERT_OK(other);
        CO_ASSERT_FALSE(other->stat.asFile().exclusiveWriteToken.has_value());
      } else {
        auto other = co_await openSessionless(inode->id);
        CO_ASSERT_OK(other);
        CO_ASSERT_FALSE(other->stat.asFile().exclusiveWriteToken.has_value());
      }
      storage_->queries = 0;
      auto completed =
          co_await runBatch(inode->id, {openTruncateRequest(*inode, owner.client, opened->exclusiveWriteToken)});
      CO_ASSERT_OK(completed);
      CO_ASSERT_EQ(storage_->queries.load(), 1);
    }
  }());
}

TEST_F(TestSessionlessWrite, ZeroCredentialIsTrustedOnlyAsARealOneWouldBe) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // 0: trusted; 1: switch off; 2: stale version; 3: another write hint beyond the target;
    // 4: other write sessions do not matter to the caller's own claim; 5: no write access.
    for (int mode = 0; mode < 6; ++mode) {
      SCOPED_TRACE(mode);
      // Mode 5 needs a file another user may not write.
      auto inode = co_await createFile(8192, Permission(0644));
      CO_ASSERT_OK(inode);
      config_.set_trust_zero_write_token(mode != 1);
      auto req = truncateRequest(*inode, 512);
      req.exclusiveWriteToken = Uuid::zero();
      if (mode == 2) req.truncateHint->truncateVer = 1;
      // Mode 5 acts as another user: 0644 denies it writing.
      if (mode >= 5) req.user = flat::UserInfo(flat::Uid(1000), flat::Gid(1000), "");
      std::vector<SyncReq> syncs{req};
      if (mode == 3) {
        SyncReq write({}, inode->id, true, {}, {}, false);
        write.lengthHint = VersionedLength{4096, 0};
        syncs.push_back(write);
      }
      if (mode == 4) {
        CO_AWAIT_ASSERT_OK(storeSession(inode->id, newSession()));
        CO_AWAIT_ASSERT_OK(storeSession(inode->id, newSession()));
      }
      storage_->queries = 0;
      auto result = co_await runBatch(inode->id, syncs);
      CO_ASSERT_OK(result);
      const bool trusted = mode == 0 || mode == 4;
      // Without trust the storage query finds no data in this fixture.
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{trusted ? 512u : 0u, 1}));
      CO_ASSERT_EQ(storage_->queries.load(), trusted ? 0 : 1);
    }
  }());
}

TEST_F(TestSessionlessWrite, SessionlessCreateReplayRevokesALaterCredential) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config_.set_allow_sessionless_write_open(true);
    CreateReq original({}, PathAt("sessionless-replay"), std::nullopt, O_RDWR | O_CREAT | O_EXCL, Permission(0644));
    auto created = co_await meta_->getOperator().create(original);
    CO_ASSERT_OK(created);
    auto inode = created->stat.id;
    auto owner = newSession();
    auto opened = co_await openFile(inode, owner, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->exclusiveWriteToken.has_value());

    auto replay = co_await meta_->getOperator().create(original);
    CO_ASSERT_OK(replay);
    CO_ASSERT_EQ(replay->stat.id, inode);
    CO_ASSERT_FALSE(replay->stat.asFile().exclusiveWriteToken.has_value());
    storage_->queries = 0;
    auto completed =
        co_await runBatch(inode, {openTruncateRequest(opened->stat, owner.client, opened->exclusiveWriteToken)});
    CO_ASSERT_OK(completed);
    CO_ASSERT_EQ(storage_->queries.load(), 1);
  }());
}

struct LegacySyncReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(updateLength, false);
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(truncated, false);
  SERDE_STRUCT_FIELD(lengthHint, std::optional<VersionedLength>());
};

TEST(TestTruncateSyncProtocol, AppendedTruncateFieldsKeepMainWireFormatReadable) {
  LegacySyncReq old;
  old.client = ClientId::random();
  old.inode = InodeId(100);
  old.updateLength = true;
  old.truncated = true;
  SyncReq decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(old)));
  EXPECT_FALSE(decoded.truncateHint);
  EXPECT_FALSE(decoded.exclusiveWriteToken);
  EXPECT_TRUE(decoded.truncated);
  decoded.truncateHint = VersionedLength{0, 3};
  decoded.exclusiveWriteToken = Uuid::random();
  ASSERT_OK(decoded.valid());
  LegacySyncReq oldReader;
  ASSERT_OK(serde::deserialize(oldReader, serde::serialize(decoded)));
  EXPECT_EQ(oldReader.client, old.client);
  EXPECT_EQ(oldReader.inode, old.inode);
  EXPECT_TRUE(oldReader.updateLength);
  EXPECT_TRUE(oldReader.truncated);
  EXPECT_FALSE(oldReader.lengthHint);
  SyncReq roundtrip;
  ASSERT_OK(serde::deserialize(roundtrip, serde::serialize(decoded)));
  EXPECT_EQ(roundtrip.truncateHint, decoded.truncateHint);
  EXPECT_EQ(roundtrip.exclusiveWriteToken, decoded.exclusiveWriteToken);
}

TEST(TestTruncateSyncProtocol, ZeroCredentialOnlyOnTruncate) {
  // The credential is echoed on any sync, not only a zero-length truncate completion.
  SyncReq req({}, InodeId(100), true, {}, {}, true);
  req.client = ClientId::random();
  req.exclusiveWriteToken = Uuid::random();
  ASSERT_OK(req.valid());
  req.truncateHint = VersionedLength{1, 3};
  ASSERT_OK(req.valid());
  // The zero UUID is a caller's claim to be the only writer, meaningful on a truncate only.
  req.exclusiveWriteToken = Uuid::zero();
  ASSERT_OK(req.valid());
  req.truncateHint.reset();
  req.truncated = false;
  EXPECT_FALSE(req.valid());
  req.exclusiveWriteToken.reset();
  ASSERT_OK(req.valid());
}

struct LegacyOpenRsp : RspBase {
  SERDE_STRUCT_FIELD(_unused, (uint32_t)0);
  SERDE_STRUCT_FIELD(stat, meta::Inode());
  SERDE_STRUCT_FIELD(needTruncate, false);
};

struct LegacyCreateRsp : RspBase {
  SERDE_STRUCT_FIELD(stat, meta::Inode());
  SERDE_STRUCT_FIELD(needTruncate, false);
};

TEST(TestTruncateSyncProtocol, OpenAndCreateTokensAreAppendOnly) {
  LegacyOpenRsp oldOpen;
  oldOpen.stat = meta::Inode(InodeId(100), InodeData{File{}});
  oldOpen.needTruncate = true;
  OpenRsp newOpen;
  ASSERT_OK(serde::deserialize(newOpen, serde::serialize(oldOpen)));
  EXPECT_EQ(newOpen.stat, oldOpen.stat);
  EXPECT_TRUE(newOpen.needTruncate);
  EXPECT_FALSE(newOpen.exclusiveWriteToken);
  newOpen.exclusiveWriteToken = Uuid::random();
  LegacyOpenRsp oldOpenReader;
  ASSERT_OK(serde::deserialize(oldOpenReader, serde::serialize(newOpen)));
  EXPECT_EQ(oldOpenReader.stat, oldOpen.stat);
  EXPECT_TRUE(oldOpenReader.needTruncate);

  LegacyCreateRsp oldCreate;
  oldCreate.stat = oldOpen.stat;
  oldCreate.needTruncate = true;
  CreateRsp newCreate;
  ASSERT_OK(serde::deserialize(newCreate, serde::serialize(oldCreate)));
  EXPECT_EQ(newCreate.stat, oldCreate.stat);
  EXPECT_TRUE(newCreate.needTruncate);
  EXPECT_FALSE(newCreate.exclusiveWriteToken);
  newCreate.exclusiveWriteToken = Uuid::random();
  LegacyCreateRsp oldCreateReader;
  ASSERT_OK(serde::deserialize(oldCreateReader, serde::serialize(newCreate)));
  EXPECT_EQ(oldCreateReader.stat, oldCreate.stat);
  EXPECT_TRUE(oldCreateReader.needTruncate);
}

struct LegacyFile {
  SERDE_STRUCT_FIELD(length, uint64_t(0));
  SERDE_STRUCT_FIELD(truncateVer, uint64_t(0));
  SERDE_STRUCT_FIELD(layout, Layout());
  SERDE_STRUCT_FIELD(flags, File::Flags(0));
  SERDE_STRUCT_FIELD(dynStripe, uint32_t(0));
  SERDE_STRUCT_FIELD(secondaryLayout, std::optional<Layout>());
  SERDE_STRUCT_FIELD(secondaryLayoutStatus, SecondaryLayoutStatus());
  SERDE_STRUCT_FIELD(physicalSize, std::optional<uint64_t>());
};

TEST(TestTruncateSyncProtocol, PendingCredentialPreservesStoredFileWireFormat) {
  LegacyFile old;
  old.length = 8192;
  old.truncateVer = 3;
  old.dynStripe = 2;
  old.physicalSize = 16384;
  File decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(old)));
  EXPECT_EQ(decoded.length, old.length);
  EXPECT_EQ(decoded.truncateVer, old.truncateVer);
  EXPECT_EQ(decoded.dynStripe, old.dynStripe);
  EXPECT_EQ(decoded.physicalSize, old.physicalSize);
  EXPECT_FALSE(decoded.exclusiveWriteToken);
  decoded.exclusiveWriteToken = Uuid::random();
  LegacyFile oldReader;
  ASSERT_OK(serde::deserialize(oldReader, serde::serialize(decoded)));
  EXPECT_EQ(oldReader.length, old.length);
  EXPECT_EQ(oldReader.truncateVer, old.truncateVer);
  EXPECT_EQ(oldReader.dynStripe, old.dynStripe);
  EXPECT_EQ(oldReader.physicalSize, old.physicalSize);
  File roundtrip;
  ASSERT_OK(serde::deserialize(roundtrip, serde::serialize(decoded)));
  EXPECT_EQ(roundtrip.exclusiveWriteToken, decoded.exclusiveWriteToken);
}

TEST(TestTruncateSyncProtocol, CompletionCredentialFeatureDefaultsOff) {
  Config config;
  EXPECT_FALSE(config.otrunc_completion_hint());
}

}  // namespace
}  // namespace hf3fs::meta::server
