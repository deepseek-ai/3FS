#include <fcntl.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <optional>
#include <string>

#include "client/storage/StorageClientInMem.h"
#include "common/serde/Serde.h"
#include "meta/components/ResultCache.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

class TestSyncCloseReplay : public MetaTestBase<mem::MemKV> {
 protected:
  void SetUp() override {
    MetaTestBase<mem::MemKV>::SetUp();
    config_.set_num_meta(1);
    config_.mock_meta().set_dynamic_stripe(false);
    config_.mock_meta().set_test_random_layout_version(false);
  }

  static Layout layout() { return Layout::newChainList(4096, {flat::ChainId(100001)}); }

  static CoTask<void> storageError(MockCluster &cluster, Result<Void> error) {
    co_await dynamic_cast<storage::client::StorageClientInMem &>(cluster.meta().getStorageClient())
        .injectErrorOnChain(flat::ChainId(100001), std::move(error));
  }

  MockCluster::Config config_;
};

TEST_F(TestSyncCloseReplay, SuccessfulResponsesSurviveStorageErrors) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config_);
    auto &meta = cluster.meta().getOperator();
    auto session = MetaTestHelper::randomSession();
    auto created = co_await meta.create({SUPER_USER, PathAt("replay"), session, O_RDWR | O_EXCL, p644, layout()});
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    co_await randomWrite(meta, cluster.meta().getStorageClient(), inode, 0, 128);

    SyncReq sync(SUPER_USER, inode.id, true, {}, {});
    CloseReq close(SUPER_USER, inode.id, session, true, {}, {});
    auto synced = co_await meta.sync(sync);
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->stat.asFile().length, 128);
    auto closed = co_await meta.close(close);
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(closed->stat.asFile().length, 128);
    CO_ASSERT_SESSION_CNTS(0);

    // Later changes must not replace the response of an already-completed request.
    co_await randomWrite(meta, cluster.meta().getStorageClient(), inode, 128, 128);
    CO_ASSERT_OK(
        co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, PathAt(inode.id), AtFlags(), {}, {}, p777)));
    co_await storageError(cluster, makeError(StorageClientCode::kChecksumMismatch));
    auto syncReplay = co_await meta.sync(sync);
    auto closeReplay = co_await meta.close(close);
    CO_ASSERT_OK(syncReplay);
    CO_ASSERT_OK(closeReplay);
    CO_ASSERT_TRUE(serde::equals(*syncReplay, *synced));
    CO_ASSERT_TRUE(serde::equals(*closeReplay, *closed));

    // New requests still query storage, and their transient failures are not cached.
    sync.uuid = Uuid::random();
    close.uuid = Uuid::random();
    CO_ASSERT_ERROR(co_await meta.sync(sync), StorageClientCode::kChecksumMismatch);
    CO_ASSERT_ERROR(co_await meta.close(close), StorageClientCode::kChecksumMismatch);
    co_await storageError(cluster, Void{});
    auto syncRetry = co_await meta.sync(sync);
    auto closeRetry = co_await meta.close(close);
    CO_ASSERT_OK(syncRetry);
    CO_ASSERT_OK(closeRetry);
    CO_ASSERT_EQ(syncRetry->stat.asFile().length, 256);
    CO_ASSERT_EQ(closeRetry->stat.asFile().length, 256);
    CO_ASSERT_EQ(syncRetry->stat.acl.perm, p777);
    CO_ASSERT_EQ(closeRetry->stat.acl.perm, p777);
  }());
}

TEST_F(TestSyncCloseReplay, QueuedRetries) {
  // ManualExecutor requires cache-line alignment that coroutine frames do not guarantee.
  folly::ManualExecutor executor;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config_);
    auto &meta = cluster.meta().getOperator();
    auto session = MetaTestHelper::randomSession();
    auto created = co_await meta.create({SUPER_USER, PathAt("queued"), session, O_RDWR | O_EXCL, p644, layout()});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;

    SyncReq sync(SUPER_USER, id, true, {}, {});
    CloseReq close(SUPER_USER, id, session, true, {}, {});
    BatchedOp::Waiter<SyncReq, SyncRsp> firstSync(sync), retrySync(sync);
    BatchedOp::Waiter<CloseReq, CloseRsp> firstClose(close), retryClose(close);
    auto first = meta.addBatchReq(id, firstSync);
    CO_ASSERT_TRUE(first);
    first->add(firstClose);

    // Both retries arrive while the first batch has not finished.
    auto next = meta.addBatchReq(id, retrySync);
    CO_ASSERT_TRUE(next);
    CO_ASSERT_FALSE(meta.addBatchReq(id, retryClose));
    CO_ASSERT_FALSE(retrySync.baton.ready());
    CO_ASSERT_FALSE(retryClose.baton.ready());
    CO_ASSERT_OK(co_await meta.runBatch(id, std::move(first)));
    CO_ASSERT_OK(firstSync.getResult());
    CO_ASSERT_OK(firstClose.getResult());
    CO_ASSERT_TRUE(retrySync.baton.ready());

    // The queued batch must recheck the cache after the first commit.
    co_await storageError(cluster, makeError(StorageClientCode::kChecksumMismatch));
    CO_ASSERT_OK(co_await meta.runBatch(id, std::move(next)));
    CO_ASSERT_OK(retrySync.getResult());
    CO_ASSERT_OK(retryClose.getResult());
    CO_ASSERT_TRUE(serde::equals(*retrySync.getResult(), *firstSync.getResult()));
    CO_ASSERT_TRUE(serde::equals(*retryClose.getResult(), *firstClose.getResult()));
    CO_ASSERT_SESSION_CNTS(0);

    // A completed retry must also bypass an unrelated pending batch on this inode.
    BatchedOp::Waiter<SyncReq, SyncRsp> unrelated(SyncReq(SUPER_USER, id, true, {}, {}));
    auto blocked = meta.addBatchReq(id, unrelated);
    CO_ASSERT_TRUE(blocked);
    auto syncFuture = meta.sync(sync).scheduleOn(&executor).start();
    auto closeFuture = meta.close(close).scheduleOn(&executor).start();
    executor.drain();
    EXPECT_TRUE(syncFuture.isReady());
    EXPECT_TRUE(closeFuture.isReady());

    // Release the pending batch even if either readiness assertion failed.
    CO_ASSERT_ERROR(co_await meta.runBatch(id, std::move(blocked)), StorageClientCode::kChecksumMismatch);
    CO_ASSERT_ERROR(unrelated.getResult(), StorageClientCode::kChecksumMismatch);
    executor.drain();
    auto immediateSync = co_await std::move(syncFuture);
    auto immediateClose = co_await std::move(closeFuture);
    CO_ASSERT_OK(immediateSync);
    CO_ASSERT_OK(immediateClose);
    CO_ASSERT_TRUE(serde::equals(*immediateSync, *firstSync.getResult()));
    CO_ASSERT_TRUE(serde::equals(*immediateClose, *firstClose.getResult()));
  }());
}

TEST_F(TestSyncCloseReplay, MixedBatch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config_);
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("mixed"), {}, O_EXCL, p644, layout()});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;

    SyncReq truncated(SUPER_USER, id, true, {}, {}, true, VersionedLength{100, 0});
    auto synced = co_await meta.sync(truncated);
    CO_ASSERT_OK(synced);
    CO_ASSERT_EQ(synced->stat.asFile().getVersionedLength(), (VersionedLength{0, 1}));
    CloseReq close(SUPER_USER, id, MetaTestHelper::randomSession(), true, {}, {});
    auto closed = co_await meta.close(close);
    CO_ASSERT_OK(closed);

    // Cached truncated/updateLength requests must not discard this new request's hint.
    co_await storageError(cluster, makeError(StorageClientCode::kChecksumMismatch));
    SyncReq fresh(SUPER_USER, id, true, {}, {}, false, VersionedLength{2048, 1});
    BatchedOp::Waiter<SyncReq, SyncRsp> syncReplay(truncated), freshSync(fresh);
    BatchedOp::Waiter<CloseReq, CloseRsp> closeReplay(close);
    auto mixed = meta.addBatchReq(id, syncReplay);
    CO_ASSERT_TRUE(mixed);
    mixed->add(closeReplay);
    mixed->add(freshSync);
    CO_ASSERT_FALSE(mixed->replayCachedResults());
    mixed->retry(Status(TransactionCode::kConflict));
    CO_ASSERT_OK(syncReplay.getResult());
    CO_ASSERT_OK(closeReplay.getResult());
    CO_ASSERT_FALSE(freshSync.result);
    CO_ASSERT_OK(co_await meta.runBatch(id, std::move(mixed)));
    CO_ASSERT_OK(syncReplay.getResult());
    CO_ASSERT_OK(closeReplay.getResult());
    CO_ASSERT_OK(freshSync.getResult());
    CO_ASSERT_TRUE(serde::equals(*syncReplay.getResult(), *synced));
    CO_ASSERT_TRUE(serde::equals(*closeReplay.getResult(), *closed));
    CO_ASSERT_EQ(freshSync.getResult()->stat.asFile().getVersionedLength(), (VersionedLength{2048, 1}));

    // A later failing request in the same batch cannot turn a cached success into an error.
    BatchedOp::Waiter<SyncReq, SyncRsp> syncReplay2(truncated), failing(SyncReq(SUPER_USER, id, true, {}, {}));
    BatchedOp::Waiter<CloseReq, CloseRsp> closeReplay2(close);
    auto failingBatch = meta.addBatchReq(id, syncReplay2);
    CO_ASSERT_TRUE(failingBatch);
    failingBatch->add(closeReplay2);
    failingBatch->add(failing);
    CO_ASSERT_ERROR(co_await meta.runBatch(id, std::move(failingBatch)), StorageClientCode::kChecksumMismatch);
    CO_ASSERT_OK(syncReplay2.getResult());
    CO_ASSERT_OK(closeReplay2.getResult());
    CO_ASSERT_ERROR(failing.getResult(), StorageClientCode::kChecksumMismatch);
    CO_ASSERT_TRUE(serde::equals(*syncReplay2.getResult(), *synced));
    CO_ASSERT_TRUE(serde::equals(*closeReplay2.getResult(), *closed));
  }());
}

TEST_F(TestSyncCloseReplay, AtimeAndLengthOnlyCacheAdmission) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config_);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto &cache = store.getResultCache();
    auto created = co_await meta.create({SUPER_USER, PathAt("cache-admission"), {}, O_EXCL, p644, layout()});
    CO_ASSERT_OK(created);
    auto id = created->stat.id;
    using Method = ResultCache::Method;
    auto key = [](const auto &req, Method method) -> ResultCache::Key {
      return {req.client.uuid, req.uuid, method, req.inode, req.user.uid};
    };

    // Atime-only requests must not query storage or occupy the result cache.
    co_await storageError(cluster, makeError(StorageClientCode::kChecksumMismatch));
    SyncReq metadataSync(SUPER_USER, id, false, UtcClock::now(), std::nullopt);
    CloseReq metadataClose(SUPER_USER, id, MetaTestHelper::randomSession(), false, UtcClock::now(), std::nullopt);
    CO_ASSERT_OK(co_await meta.sync(metadataSync));
    CO_ASSERT_OK(co_await meta.close(metadataClose));
    CO_ASSERT_FALSE(cache.get(key(metadataSync, Method::Sync)));
    CO_ASSERT_FALSE(cache.get(key(metadataClose, Method::Close)));
    CO_ASSERT_EQ(cache.size(), 0);

    // Updating the length entirely from a hint also needs no cached response.
    SyncReq hintedSync(SUPER_USER, id, true, {}, {}, false, VersionedLength{128, 0});
    CloseReq hintedClose(SUPER_USER, id, MetaTestHelper::randomSession(), true, {}, {});
    hintedClose.lengthHint = VersionedLength{256, 0};
    auto synced = co_await meta.sync(hintedSync);
    auto closed = co_await meta.close(hintedClose);
    CO_ASSERT_OK(synced);
    CO_ASSERT_OK(closed);
    CO_ASSERT_EQ(synced->stat.asFile().length, 128);
    CO_ASSERT_EQ(closed->stat.asFile().length, 256);
    CO_ASSERT_FALSE(cache.get(key(hintedSync, Method::Sync)));
    CO_ASSERT_FALSE(cache.get(key(hintedClose, Method::Close)));
    CO_ASSERT_EQ(cache.size(), 0);
    co_await storageError(cluster, Void{});

    // A storage query in the batch admits only the request needing its length.
    SyncReq querySync(SUPER_USER, id, true, {}, {});
    metadataClose.uuid = Uuid::random();
    BatchedOp::Waiter<SyncReq, SyncRsp> syncWaiter(querySync);
    BatchedOp::Waiter<CloseReq, CloseRsp> metadataCloseWaiter(metadataClose);
    BatchedOp syncBatch(store, id);
    syncBatch.add(syncWaiter);
    syncBatch.add(metadataCloseWaiter);
    auto syncTxn = kvEngine()->createReadWriteTransaction();
    auto syncResult = co_await syncBatch.run(*syncTxn);
    CO_ASSERT_OK(syncResult);
    CO_ASSERT_OK(co_await syncTxn->commit());
    syncBatch.finish(syncResult);
    CO_ASSERT_OK(syncWaiter.getResult());
    CO_ASSERT_OK(metadataCloseWaiter.getResult());
    CO_ASSERT_TRUE(cache.get(key(querySync, Method::Sync)));
    CO_ASSERT_FALSE(cache.get(key(metadataClose, Method::Close)));
    CO_ASSERT_EQ(cache.size(), 1);

    CloseReq queryClose(SUPER_USER, id, MetaTestHelper::randomSession(), true, {}, {});
    CloseReq invalidClose(SUPER_USER, id, {}, true, {}, {});
    metadataSync.uuid = Uuid::random();
    BatchedOp::Waiter<CloseReq, CloseRsp> closeWaiter(queryClose), invalidWaiter(invalidClose);
    BatchedOp::Waiter<SyncReq, SyncRsp> metadataSyncWaiter(metadataSync);
    BatchedOp closeBatch(store, id);
    closeBatch.add(closeWaiter);
    closeBatch.add(metadataSyncWaiter);
    closeBatch.add(invalidWaiter);
    auto closeTxn = kvEngine()->createReadWriteTransaction();
    auto closeResult = co_await closeBatch.run(*closeTxn);
    CO_ASSERT_OK(closeResult);
    CO_ASSERT_OK(co_await closeTxn->commit());
    closeBatch.finish(closeResult);
    CO_ASSERT_OK(closeWaiter.getResult());
    CO_ASSERT_OK(metadataSyncWaiter.getResult());
    CO_ASSERT_ERROR(invalidWaiter.getResult(), StatusCode::kInvalidArg);
    CO_ASSERT_TRUE(cache.get(key(queryClose, Method::Close)));
    CO_ASSERT_FALSE(cache.get(key(metadataSync, Method::Sync)));
    CO_ASSERT_FALSE(cache.get(key(invalidClose, Method::Close)));
    CO_ASSERT_EQ(cache.size(), 2);
  }());
}

TEST_F(TestSyncCloseReplay, TimeEventsReplayWithoutStorageQuery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config_);
    auto &meta = cluster.meta().getOperator();
    // No-length write, hinted write, and a neutral overwrite without length growth.
    for (int mode = 0; mode < 3; ++mode) {
      auto created = co_await meta.create({SUPER_USER, PathAt(std::to_string(mode)), {}, O_EXCL, p644, layout()});
      CO_ASSERT_OK(created);
      auto id = created->stat.id;
      auto time = mode == 2 ? std::optional<UtcTime>() : std::optional(UtcClock::now() + 1_s);
      SyncReq sync(SUPER_USER, id, mode != 0, {}, time);
      CloseReq close(SUPER_USER, id, MetaTestHelper::randomSession(), mode != 0, {}, time);
      if (mode != 0) sync.lengthHint = close.lengthHint = VersionedLength{mode == 1 ? 128u : 0u, 0};
      sync.timeNeutral = close.timeNeutral = mode == 2;
      co_await storageError(cluster, makeError(StorageClientCode::kChecksumMismatch));
      auto synced = co_await meta.sync(sync);
      auto closed = co_await meta.close(close);
      CO_ASSERT_OK(synced);
      CO_ASSERT_OK(closed);
      if (mode == 2) {
        CO_ASSERT_EQ(synced->stat.ctime, created->stat.ctime);
        CO_ASSERT_EQ(closed->stat.ctime, synced->stat.ctime);
        CO_ASSERT_EQ(closed->stat.mtime, created->stat.mtime);
      } else {
        CO_ASSERT_GT(synced->stat.ctime, created->stat.ctime);
        CO_ASSERT_GT(closed->stat.ctime, synced->stat.ctime);
      }
      auto future = UtcClock::now() + 1_h;
      auto changed = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, id, AtFlags(), {}, future));
      CO_ASSERT_OK(changed);
      auto replaySync = co_await meta.sync(sync);
      auto replayClose = co_await meta.close(close);
      CO_ASSERT_OK(replaySync);
      CO_ASSERT_OK(replayClose);
      CO_ASSERT_TRUE(serde::equals(*replaySync, *synced));
      CO_ASSERT_TRUE(serde::equals(*replayClose, *closed));
      auto after = co_await meta.stat({SUPER_USER, id, AtFlags()});
      CO_ASSERT_OK(after);
      CO_ASSERT_EQ(after->stat.mtime, future);
      CO_ASSERT_EQ(after->stat.ctime, changed->stat.ctime);
      if (mode == 0) {
        // Mixed-batch lookup must also replay no-length write events.
        BatchedOp::Waiter<SyncReq, SyncRsp> oldSync(sync), fresh(SyncReq(SUPER_USER, id, false, {}, {}));
        BatchedOp::Waiter<CloseReq, CloseRsp> oldClose(close);
        BatchedOp batch(cluster.meta().getStore(), id);
        batch.add(oldSync);
        batch.add(oldClose);
        batch.add(fresh);
        CO_ASSERT_FALSE(batch.replayCachedResults());
        CO_ASSERT_TRUE(oldSync.replayed && oldClose.replayed);
        CO_ASSERT_FALSE(fresh.replayed);
      }
      co_await storageError(cluster, Void{});
    }
  }());
}

TEST_F(TestSyncCloseReplay, CommitFailureDoesNotPublishResults) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config_);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    auto &cache = store.getResultCache();
    auto session = MetaTestHelper::randomSession();
    auto created = co_await meta.create({SUPER_USER, PathAt("conflict"), session, O_RDWR | O_EXCL, p644, layout()});
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    co_await randomWrite(meta, cluster.meta().getStorageClient(), inode, 0, 128);

    SyncReq sync(SUPER_USER, inode.id, true, {}, {});
    CloseReq close(SUPER_USER, inode.id, session, true, {}, {});
    ResultCache::Key syncKey{sync.client.uuid, sync.uuid, ResultCache::Method::Sync, inode.id, sync.user.uid};
    ResultCache::Key closeKey{close.client.uuid, close.uuid, ResultCache::Method::Close, inode.id, close.user.uid};
    BatchedOp::Waiter<SyncReq, SyncRsp> syncWaiter(sync);
    BatchedOp::Waiter<CloseReq, CloseRsp> closeWaiter(close);
    BatchedOp batch(store, inode.id);
    batch.add(syncWaiter);
    batch.add(closeWaiter);
    auto txn = kvEngine()->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_FALSE(cache.get(syncKey));
    CO_ASSERT_FALSE(cache.get(closeKey));

    // Change the inode after the batch read it, forcing its commit to fail.
    CO_ASSERT_OK(
        co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, PathAt(inode.id), AtFlags(), {}, {}, p777)));
    auto committed = co_await txn->commit();
    CO_ASSERT_ERROR(committed, TransactionCode::kConflict);
    batch.finish(makeError(committed.error()));
    CO_ASSERT_ERROR(syncWaiter.getResult(), TransactionCode::kConflict);
    CO_ASSERT_ERROR(closeWaiter.getResult(), TransactionCode::kConflict);
    CO_ASSERT_FALSE(cache.get(syncKey));
    CO_ASSERT_FALSE(cache.get(closeKey));
    CO_ASSERT_SESSION_CNTS(1);

    co_await storageError(cluster, makeError(StorageClientCode::kChecksumMismatch));
    CO_ASSERT_ERROR(co_await meta.sync(sync), StorageClientCode::kChecksumMismatch);
    CO_ASSERT_ERROR(co_await meta.close(close), StorageClientCode::kChecksumMismatch);
    co_await storageError(cluster, Void{});
    CO_ASSERT_OK(co_await meta.sync(sync));
    CO_ASSERT_OK(co_await meta.close(close));
    CO_ASSERT_SESSION_CNTS(0);
  }());
}

}  // namespace hf3fs::meta::server
