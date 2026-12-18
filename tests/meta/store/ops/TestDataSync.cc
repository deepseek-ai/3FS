#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <utility>

#include "client/storage/StorageClientInMem.h"
#include "common/serde/Serde.h"
#include "fbs/meta/FileOperation.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

class CountingSyncTransaction : public tests::UntrackedTestTransaction<kv::MemTransaction> {
 public:
  using UntrackedTestTransaction::UntrackedTestTransaction;
  size_t sets = 0;
  size_t clears = 0;

  CoTryTask<void> set(std::string_view key, std::string_view value) override {
    ++sets;
    co_return co_await MemTransaction::set(key, value);
  }
  CoTryTask<void> clear(std::string_view key) override {
    ++clears;
    co_return co_await MemTransaction::clear(key);
  }
};

class TestDataSync : public MetaTestBase<mem::MemKV> {
 protected:
  MockCluster::Config config_;

  const MockCluster::Config &config() {
    config_.set_num_meta(1);
    config_.mock_meta().set_dynamic_stripe(false);
    config_.mock_meta().set_otrunc_completion_hint(true);
    config_.mock_meta().set_lazy_eof(true);
    return config_;
  }

  SyncReq request(const Inode &inode, uint64_t length) {
    SyncReq req(SUPER_USER,
                inode.id,
                true,
                inode.atime + 1_us,
                std::max(inode.mtime, inode.ctime) + 10_us,
                false,
                VersionedLength{length, inode.asFile().truncateVer});
    req.dataSync = true;
    return req;
  }

  SyncReq lazyRequest(const Inode &inode, uint64_t length) {
    auto req = request(inode, length);
    req.allowLazyEof = true;
    req.clientFeatures = kSupportedClientFeatures;
    return req;
  }

  // A new file with a write session of this client.
  CoTryTask<CreateRsp> createWritable(MetaOperator &meta,
                                      const char *name,
                                      const Layout &layout,
                                      std::optional<SessionInfo> session = std::nullopt) {
    if (!session) session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
    co_return co_await meta.create(CreateReq(SUPER_USER, PathAt(name), session, O_RDWR | O_EXCL, p644, layout));
  }

  // A new writable file of `length` bytes that its first DataSync left lazy.
  CoTryTask<Inode> createLazy(MetaOperator &meta,
                              storage::client::StorageClient &storage,
                              const char *name,
                              const Layout &layout,
                              uint64_t length,
                              std::optional<SessionInfo> session = std::nullopt) {
    auto created = co_await createWritable(meta, name, layout, session);
    CO_RETURN_ON_ERROR(created);
    co_await randomWrite(meta, storage, created->stat, 0, length);
    auto activated = co_await meta.sync(lazyRequest(created->stat, length));
    CO_RETURN_ON_ERROR(activated);
    if (!activated->stat.hasLazyEof()) co_return makeError(MetaCode::kFoundBug, "the file did not turn lazy");
    co_return std::move(activated->stat);
  }

  CoTryTask<OpenRsp> openWriter(MetaOperator &meta, InodeId inode, SessionInfo session, int flags = O_RDWR) {
    OpenReq req(SUPER_USER, inode, session, flags);
    req.client = session.client;
    co_return co_await meta.open(req);
  }

  static storage::client::StorageClientInMem &inMemory(storage::client::StorageClient &storage) {
    return dynamic_cast<storage::client::StorageClientInMem &>(storage);
  }

  StatReq statRequest(InodeId inode) {
    StatReq req(SUPER_USER, inode, AtFlags());
    req.clientFeatures = kSupportedClientFeatures;
    return req;
  }

  CountingSyncTransaction transaction() {
    return CountingSyncTransaction(dynamic_cast<kv::MemKVEngine &>(*kvEngine()).getKV());
  }
};

TEST_F(TestDataSync, UnchangedLengthDoesNotWriteAndFullSyncStillCommitsTimes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("data-sync"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto req = request(created->stat, 0);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req);
    BatchedOp batch(cluster.meta().getStore(), req.inode);
    batch.add(waiter);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(txn.sets, 0);
    CO_ASSERT_EQ(txn.clears, 0);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    auto rsp = waiter.getResult();
    CO_ASSERT_OK(rsp);
    CO_ASSERT_FALSE(rsp->timesCommitted);
    CO_ASSERT_TRUE(serde::equals(rsp->stat, created->stat));

    // A retry, both before and after entering the batch queue, keeps the partial acknowledgement.
    auto replay = co_await meta.sync(req);
    CO_ASSERT_OK(replay);
    CO_ASSERT_TRUE(serde::equals(*rsp, *replay));
    BatchedOp::Waiter<SyncReq, SyncRsp> queued(req);
    BatchedOp retry(cluster.meta().getStore(), req.inode);
    retry.add(queued);
    CO_ASSERT_TRUE(retry.replayCachedResults().has_value());
    CO_ASSERT_FALSE(queued.getResult()->timesCommitted);

    req.dataSync = false;
    req.uuid = Uuid::random();
    auto full = co_await meta.sync(req);
    CO_ASSERT_OK(full);
    CO_ASSERT_TRUE(full->timesCommitted);
    CO_ASSERT_EQ(full->stat.atime, *req.atime);
    CO_ASSERT_EQ(full->stat.mtime, *req.mtime);
    auto stat = co_await meta.stat({SUPER_USER, req.inode, AtFlags()});
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->stat.mtime, full->stat.mtime);
  }());
}

TEST_F(TestDataSync, NoTimeEventsNeedNoMetadataWriteOrDeferredAcknowledgement) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("no-time-events"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    SyncReq req(SUPER_USER, created->stat.id, true, {}, {}, false, created->stat.asFile().getVersionedLength());
    req.dataSync = true;
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req);
    BatchedOp batch(cluster.meta().getStore(), req.inode);
    batch.add(waiter);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(txn.sets, 0);
    CO_ASSERT_EQ(txn.clears, 0);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    auto ack = waiter.getResult();
    CO_ASSERT_OK(ack);
    CO_ASSERT_TRUE(ack->timesCommitted);
    CO_ASSERT_TRUE(serde::equals(ack->stat, created->stat));
    auto replay = co_await meta.sync(req);
    CO_ASSERT_OK(replay);
    CO_ASSERT_TRUE(replay->timesCommitted);
  }());
}

TEST_F(TestDataSync, DeferredNeutralLengthMustNotConsumeExplicitMtimeProtection) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto activated = co_await createLazy(meta, storage, "neutral-lazy-time", layout, 100);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;
    co_await randomWrite(meta, storage, inode, 100, 100);
    const auto explicitMtime = inode.mtime + 1_s;
    auto utimens = co_await meta.setAttr(SetAttrReq::utimes(SUPER_USER, inode.id, AtFlags(), {}, explicitMtime));
    CO_ASSERT_OK(utimens);
    auto req = lazyRequest(inode, 200);
    req.atime.reset();
    req.mtime.reset();
    req.timeNeutral = true;
    auto deferred = co_await meta.sync(req);
    CO_ASSERT_OK(deferred);
    CO_ASSERT_FALSE(deferred->timesCommitted);
    CO_ASSERT_TRUE(deferred->stat.hasLazyEof());
    CO_ASSERT_EQ(deferred->stat.mtime, explicitMtime);
    auto persisted = co_await meta.stat(statRequest(inode.id));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_EQ(persisted->stat.asFile().length, 100);

    // A later complete sync still carries the neutral intent, so publishing the
    // length does not turn an absorbed write into another mtime event.
    req.uuid = Uuid::random();
    req.dataSync = false;
    req.allowLazyEof = false;
    auto full = co_await meta.sync(req);
    CO_ASSERT_OK(full);
    CO_ASSERT_FALSE(full->stat.hasLazyEof());
    CO_ASSERT_TRUE(full->timesCommitted);
    CO_ASSERT_EQ(full->stat.asFile().length, 200);
    CO_ASSERT_EQ(full->stat.mtime, explicitMtime);
  }());
}

TEST_F(TestDataSync, GrowthCommitsLengthAndTimesTogether) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("growth"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto req = request(created->stat, 4096);
    auto rsp = co_await meta.sync(req);
    CO_ASSERT_OK(rsp);
    CO_ASSERT_TRUE(rsp->timesCommitted);
    CO_ASSERT_EQ(rsp->stat.asFile().length, 4096);
    CO_ASSERT_EQ(rsp->stat.mtime, *req.mtime);
    CO_ASSERT_EQ(rsp->stat.ctime, *req.mtime);
    CO_ASSERT_EQ(rsp->stat.atime, *req.atime);
    auto replay = co_await meta.sync(req);
    CO_ASSERT_OK(replay);
    CO_ASSERT_TRUE(serde::equals(*rsp, *replay));
    auto stat = co_await meta.stat({SUPER_USER, req.inode, AtFlags()});
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->stat.asFile().length, 4096);
  }());
}

TEST_F(TestDataSync, PiggybacksOnSetattrAndExplicitTimesWin) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    for (bool explicitTime : {false, true}) {
      auto created = co_await meta.create({SUPER_USER, PathAt(explicitTime ? "utimes" : "chmod"), {}, O_EXCL, p644});
      CO_ASSERT_OK(created);
      auto req = request(created->stat, 0);
      auto explicitMtime = created->stat.mtime - 1_s;
      auto change = explicitTime ? SetAttrReq::utimes(SUPER_USER, req.inode, AtFlags(), {}, explicitMtime)
                                 : SetAttrReq::setPermission(SUPER_USER, PathAt(req.inode), AtFlags(), {}, {}, p777);
      BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req);
      BatchedOp::Waiter<SetAttrReq, SetAttrRsp> setattr(change);
      BatchedOp batch(cluster.meta().getStore(), req.inode);
      batch.add(waiter);
      batch.add(setattr);
      auto txn = transaction();
      auto result = co_await batch.run(txn);
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(txn.sets, 1);
      CO_ASSERT_OK(co_await txn.commit());
      batch.finish(result);
      auto rsp = waiter.getResult();
      CO_ASSERT_OK(rsp);
      CO_ASSERT_OK(setattr.getResult());
      CO_ASSERT_TRUE(rsp->timesCommitted);
      CO_ASSERT_EQ(rsp->stat.mtime, explicitTime ? explicitMtime : *req.mtime);
      CO_ASSERT_EQ(rsp->stat.atime, *req.atime);
    }
  }());
}

TEST_F(TestDataSync, EqualExplicitTimesStillCommitAndAcknowledgeDataSync) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("equal-utimens"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto req = request(created->stat, 0);
    auto change = SetAttrReq::utimes(SUPER_USER, req.inode, AtFlags(), req.atime, req.mtime);
    BatchedOp::Waiter<SyncReq, SyncRsp> syncWaiter(req);
    BatchedOp::Waiter<SetAttrReq, SetAttrRsp> attrWaiter(change);
    BatchedOp batch(cluster.meta().getStore(), req.inode);
    batch.add(syncWaiter);
    batch.add(attrWaiter);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    // setTime sees equal values after optional staging, but explicit utimens is
    // still a ctime event. Its write must prevent rollback of those equal values.
    CO_ASSERT_EQ(txn.sets, 1);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    auto synced = syncWaiter.getResult();
    CO_ASSERT_OK(synced);
    CO_ASSERT_OK(attrWaiter.getResult());
    CO_ASSERT_TRUE(synced->timesCommitted);
    CO_ASSERT_EQ(synced->stat.atime, *req.atime);
    CO_ASSERT_EQ(synced->stat.mtime, *req.mtime);
    CO_ASSERT_GT(synced->stat.ctime, *req.mtime);
    auto persisted = co_await meta.stat(statRequest(req.inode));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_EQ(persisted->stat.atime, *req.atime);
    CO_ASSERT_EQ(persisted->stat.mtime, *req.mtime);
  }());
}

TEST_F(TestDataSync, OrdinarySyncInBatchMakesOptionalTimesDurable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("mixed-sync"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto data = request(created->stat, 0);
    // The ordinary sync only updates atime. Its required write must not be lost
    // when a DataSync carries a later optional atime in the same batch.
    SyncReq full(SUPER_USER, data.inode, false, created->stat.atime + 1_us, {});
    data.atime = created->stat.atime + 2_us;
    BatchedOp::Waiter<SyncReq, SyncRsp> optional(data), required(full);
    BatchedOp batch(cluster.meta().getStore(), data.inode);
    batch.add(optional);
    batch.add(required);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(txn.sets, 1);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    CO_ASSERT_TRUE(optional.getResult()->timesCommitted);
    CO_ASSERT_TRUE(required.getResult()->timesCommitted);
    CO_ASSERT_EQ(optional.getResult()->stat.atime, *data.atime);
    CO_ASSERT_EQ(optional.getResult()->stat.mtime, *data.mtime);
    auto stat = co_await meta.stat({SUPER_USER, data.inode, AtFlags()});
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->stat.mtime, *data.mtime);
  }());
}

TEST_F(TestDataSync, SessionRemovalProvidesPiggybackAndFailureDoesNotAcknowledge) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto session = MetaTestHelper::randomSession();
    auto created = co_await meta.create({SUPER_USER, PathAt("close"), session, O_RDWR | O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto req = request(created->stat, 0);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req);
    BatchedOp::Waiter<CloseReq, CloseRsp> close({SUPER_USER, req.inode, session, false, {}, {}});
    BatchedOp batch(cluster.meta().getStore(), req.inode);
    batch.add(waiter);
    batch.add(close);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_GT(txn.clears, 0);
    CO_ASSERT_EQ(txn.sets, 1);
    batch.finish(makeError(TransactionCode::kConflict));
    CO_ASSERT_ERROR(waiter.getResult(), TransactionCode::kConflict);
    CO_ASSERT_EQ(cluster.meta().getStore().getResultCache().size(), 0);

    // Retry from fresh metadata; the uncommitted attempt must not consume optional time events.
    batch.retry(Status(TransactionCode::kConflict));
    auto retryTxn = transaction();
    result = co_await batch.run(retryTxn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await retryTxn.commit());
    batch.finish(result);
    CO_ASSERT_TRUE(waiter.getResult()->timesCommitted);
    CO_ASSERT_EQ(waiter.getResult()->stat.mtime, *req.mtime);
  }());
}

TEST_F(TestDataSync, UnknownLengthQueriesStorageAndNeutralGrowthPreservesMtime) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("query"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    co_await randomWrite(meta, cluster.meta().getStorageClient(), inode, 0, 4096);
    auto req = request(created->stat, 0);
    req.lengthHint.reset();
    auto rsp = co_await meta.sync(req);
    CO_ASSERT_OK(rsp);
    CO_ASSERT_EQ(rsp->stat.asFile().length, 4096);
    CO_ASSERT_TRUE(rsp->timesCommitted);

    // utimens already absorbed this write event. DataSync must not overwrite its mtime.
    auto neutral = request(rsp->stat, 8192);
    neutral.mtime.reset();
    neutral.timeNeutral = true;
    auto grown = co_await meta.sync(neutral);
    CO_ASSERT_OK(grown);
    CO_ASSERT_TRUE(grown->timesCommitted);
    CO_ASSERT_EQ(grown->stat.asFile().length, 8192);
    CO_ASSERT_EQ(grown->stat.mtime, rsp->stat.mtime);
    CO_ASSERT_GT(grown->stat.ctime, rsp->stat.ctime);
  }());
}

TEST_F(TestDataSync, LazyEofKeepsAnchorUntilGrowthCrossesChunkBoundary) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto created = co_await createWritable(meta, "lazy-growth", layout);
    CO_ASSERT_OK(created);
    Inode inode = created->stat;

    // First publication activates lazy EOF in the same write that publishes length.
    co_await randomWrite(meta, storage, inode, 0, 100);
    auto first = co_await meta.sync(lazyRequest(inode, 100));
    CO_ASSERT_OK(first);
    CO_ASSERT_TRUE(first->stat.hasLazyEof());
    CO_ASSERT_TRUE(first->timesCommitted);
    CO_ASSERT_EQ(first->stat.asFile().length, 100);
    auto persisted = co_await meta.stat(statRequest(inode.id));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_TRUE(persisted->stat.hasLazyEof());
    CO_ASSERT_EQ(persisted->stat.asFile().length, 100);
    inode = first->stat;

    // EOF at the exact boundary still belongs to chunk zero; byte 4097 moves it
    // to chunk one. Each request has a fresh UUID and writes real storage data.
    uint64_t previousLength = 100;
    for (uint64_t end : {200u, 4096u, 4097u}) {
      co_await randomWrite(meta, storage, inode, previousLength, end - previousLength);
      auto req = lazyRequest(inode, end);
      BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req);
      BatchedOp batch(cluster.meta().getStore(), inode.id);
      batch.add(waiter);
      auto txn = transaction();
      auto result = co_await batch.run(txn);
      CO_ASSERT_OK(result);
      const bool crossedChunk = end == 4097;
      CO_ASSERT_EQ(txn.sets, crossedChunk ? 1 : 0);
      CO_ASSERT_EQ(txn.clears, 0);
      CO_ASSERT_OK(co_await txn.commit());
      batch.finish(result);
      auto ack = waiter.getResult();
      CO_ASSERT_OK(ack);
      CO_ASSERT_TRUE(ack->stat.hasLazyEof());
      CO_ASSERT_EQ(ack->stat.asFile().length, end);
      CO_ASSERT_EQ(ack->timesCommitted, crossedChunk);

      // MetaOperator::stat returns the persisted representation, not a client-side
      // resolved size: a length-only acknowledgement must not overwrite the anchor.
      persisted = co_await meta.stat(statRequest(inode.id));
      CO_ASSERT_OK(persisted);
      CO_ASSERT_TRUE(persisted->stat.hasLazyEof());
      CO_ASSERT_EQ(persisted->stat.asFile().length, crossedChunk ? end : 100);
      if (!crossedChunk) {
        CO_ASSERT_EQ(persisted->stat.mtime, first->stat.mtime);
      }
      inode = ack->stat;
      previousLength = end;
    }
  }());
}

// A previous owner's commit may land after the membership changed. Moving a lazy anchor is
// guarded by the inode alone, but setting or clearing lazy EOF and, while lazy EOF is possible,
// removing a write session must land first: what they would invalidate leaves no write to
// conflict with.
TEST_F(TestDataSync, LazyEofCommitsPrecedeMembershipChange) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    auto &store = cluster.meta().getStore();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    const auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
    auto created = co_await createWritable(meta, "lazy-fence", layout, session);
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    const auto inodeKey = MetaTestHelper::getInodeKey(inode.id);
    const String fence(kv::kMetadataVersionKey);

    // Runs one request alone, checks the exact conflict sets of its commit, commits it and takes
    // the inode it returns.
    auto alone = [&](auto req, std::vector<String> reads, std::vector<String> writes) -> CoTask<void> {
      using Req = decltype(req);
      using Rsp = std::conditional_t<std::is_same_v<Req, SyncReq>, SyncRsp, CloseRsp>;
      BatchedOp::Waiter<Req, Rsp> waiter(std::move(req));
      BatchedOp batch(store, inode.id);
      batch.add(waiter);
      auto txn = transaction();
      auto result = co_await batch.run(txn);
      CO_ASSERT_OK(result);
      CO_ASSERT_TRUE(txn.checkConflictSet(reads, writes, true));
      CO_ASSERT_OK(co_await txn.commit());
      batch.finish(result);
      auto rsp = waiter.getResult();
      CO_ASSERT_OK(rsp);
      inode = rsp->stat;
    };

    // Activating lazy EOF is fenced.
    co_await randomWrite(meta, storage, inode, 0, 100);
    co_await alone(lazyRequest(inode, 100), {inodeKey, fence}, {inodeKey});
    CO_ASSERT_TRUE(inode.hasLazyEof());

    // Crossing into chunk one only moves the anchor, which the inode alone guards.
    co_await randomWrite(meta, storage, inode, 100, 4000);
    co_await alone(lazyRequest(inode, 4100), {inodeKey}, {inodeKey});
    CO_ASSERT_TRUE(inode.hasLazyEof());
    CO_ASSERT_EQ(inode.asFile().length, 4100);

    // A full sync publishes the EOF from the anchor chunk's tail: clearing lazy EOF is fenced.
    co_await randomWrite(meta, storage, inode, 4100, 100);
    auto full = request(inode, 4100);
    full.dataSync = false;
    full.clientFeatures = kSupportedClientFeatures;
    co_await alone(full, {inodeKey, fence}, {inodeKey});
    CO_ASSERT_FALSE(inode.hasLazyEof());
    CO_ASSERT_EQ(inode.asFile().getVersionedLength(), (VersionedLength{4200, 0}));

    // While lazy EOF is enabled, removing a write session is fenced even if the file is not lazy:
    // the file may turn lazy at the new owner, whose last writer's close publishes only if it sees
    // no other session.
    co_await alone(CloseReq(SUPER_USER, inode.id, session, false, {}, {}),
                   {fence},
                   {MetaTestHelper::getInodeSessionKey(FileSession::create(inode.id, session))});
    CO_ASSERT_SESSION_CNTS(0);
  }());
}

TEST_F(TestDataSync, FullSyncWinsMixedBatchAndLaterDataSyncCanReactivate) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto activated = co_await createLazy(meta, storage, "lazy-full-sync", layout, 100);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;

    // Both requests have stale hints: clearing the mode must read the tail chunk
    // and publish EOF=300, not the persisted anchor=100 or either hint=200.
    co_await randomWrite(meta, storage, inode, 100, 200);
    auto optionalReq = lazyRequest(inode, 200);
    auto fullReq = request(inode, 200);
    fullReq.dataSync = false;
    fullReq.clientFeatures = kSupportedClientFeatures;
    BatchedOp::Waiter<SyncReq, SyncRsp> optional(optionalReq), full(fullReq);
    BatchedOp batch(cluster.meta().getStore(), inode.id);
    batch.add(optional);
    batch.add(full);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(txn.sets, 1);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    auto fullAck = full.getResult();
    auto optionalAck = optional.getResult();
    CO_ASSERT_OK(fullAck);
    CO_ASSERT_OK(optionalAck);
    CO_ASSERT_FALSE(fullAck->stat.hasLazyEof());
    CO_ASSERT_FALSE(optionalAck->stat.hasLazyEof());
    CO_ASSERT_EQ(fullAck->stat.asFile().length, 300);
    CO_ASSERT_EQ(optionalAck->stat.asFile().length, 300);
    CO_ASSERT_TRUE(fullAck->timesCommitted);
    CO_ASSERT_TRUE(optionalAck->timesCommitted);
    auto persisted = co_await meta.stat(statRequest(inode.id));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_FALSE(persisted->stat.hasLazyEof());
    CO_ASSERT_EQ(persisted->stat.asFile().length, 300);

    // The server flag is state, not revocation of the caller's permission.
    inode = fullAck->stat;
    co_await randomWrite(meta, storage, inode, 300, 100);
    auto reactivated = co_await meta.sync(lazyRequest(inode, 400));
    CO_ASSERT_OK(reactivated);
    CO_ASSERT_TRUE(reactivated->stat.hasLazyEof());
    CO_ASSERT_TRUE(reactivated->timesCommitted);
    CO_ASSERT_EQ(reactivated->stat.asFile().length, 400);
    persisted = co_await meta.stat(statRequest(inode.id));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_TRUE(persisted->stat.hasLazyEof());
    CO_ASSERT_EQ(persisted->stat.asFile().length, 400);
  }());
}

TEST_F(TestDataSync, LegacyClientsCanReadAnchorAndMaterializeWithoutCapability) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto activated = co_await createLazy(meta, storage, "legacy-lazy", layout, 100);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;
    co_await randomWrite(meta, storage, inode, 100, 100);
    CO_ASSERT_OK(co_await meta.sync(lazyRequest(inode, 200)));

    StatReq legacyStat(SUPER_USER, inode.id, AtFlags());
    CO_ASSERT_EQ(legacyStat.clientFeatures, 0);
    auto read = co_await meta.stat(legacyStat);
    CO_ASSERT_OK(read);
    CO_ASSERT_TRUE(read->stat.hasLazyEof());
    CO_ASSERT_EQ(read->stat.asFile().length, 100);

    // Only activation requires the capability. A legacy full sync can recover
    // exact EOF using storage and return an ordinary inode.
    SyncReq legacySync(SUPER_USER, inode.id, true, {}, {});
    auto full = co_await meta.sync(legacySync);
    CO_ASSERT_OK(full);
    CO_ASSERT_FALSE(full->stat.hasLazyEof());
    CO_ASSERT_EQ(full->stat.asFile().length, 200);
    auto disallowed = lazyRequest(full->stat, 300);
    disallowed.clientFeatures = 0;
    CO_ASSERT_ERROR(co_await meta.sync(disallowed), StatusCode::kNotSupported);
  }());
}

// The first lazy-capable DataSync must not activate lazy EOF when its batch
// removes the last writer, but may still do so when another writer remains.
TEST_F(TestDataSync, FirstLazyDataSyncBatchedWithCleanupClose) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    for (bool otherWriter : {false, true}) {
      SCOPED_TRACE(otherWriter);
      const auto name = fmt::format("first-lazy-close-{}", otherWriter);
      auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
      auto created = co_await createWritable(meta, name.c_str(), layout, session);
      CO_ASSERT_OK(created);
      if (otherWriter) CO_ASSERT_OK(co_await openWriter(meta, created->stat.id, MetaTestHelper::randomSession()));
      co_await randomWrite(meta, cluster.meta().getStorageClient(), created->stat, 0, 200);
      BatchedOp::Waiter<SyncReq, SyncRsp> sync(lazyRequest(created->stat, 200));
      CloseReq req(SUPER_USER, created->stat.id, session, false, {}, {});
      req.pruneSession = true;
      BatchedOp::Waiter<CloseReq, CloseRsp> close(req);
      BatchedOp batch(cluster.meta().getStore(), created->stat.id);
      batch.add(sync);
      batch.add(close);
      auto txn = transaction();
      auto result = co_await batch.run(txn);
      CO_ASSERT_OK(result);
      CO_ASSERT_OK(co_await txn.commit());
      batch.finish(result);
      CO_ASSERT_OK(sync.getResult());
      CO_ASSERT_OK(close.getResult());
      CO_ASSERT_EQ(sync.getResult()->stat.hasLazyEof(), otherWriter);
      CO_ASSERT_EQ(close.getResult()->stat.hasLazyEof(), otherWriter);
      CO_ASSERT_SESSION_CNTS(otherWriter ? 1 : 0);
      auto persisted = co_await meta.stat(statRequest(created->stat.id));
      CO_ASSERT_OK(persisted);
      CO_ASSERT_EQ(persisted->stat.hasLazyEof(), otherWriter);
      CO_ASSERT_EQ(persisted->stat.asFile().length, 200);
    }
  }());
}

// A lazy anchor does not outlive its writers: closing the last write session publishes
// the EOF from the anchor chunk's tail. A returned storage error leaves the anchor
// in place while allowing session cleanup to proceed.
TEST_F(TestDataSync, LastWriterClosePublishesLazyEofIfStorageAnswers) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    for (bool storageDown : {true, false}) {
      SCOPED_TRACE(storageDown);
      const auto name = fmt::format("lazy-cleanup-{}", storageDown);
      auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
      auto activated = co_await createLazy(meta, storage, name.c_str(), layout, 100, session);
      CO_ASSERT_OK(activated);
      Inode inode = *activated;
      co_await randomWrite(meta, storage, inode, 100, 100);
      CO_ASSERT_OK(co_await meta.sync(lazyRequest(inode, 200)));

      // While another writer remains, a cleanup close keeps the anchor.
      auto other = MetaTestHelper::randomSession();
      CO_ASSERT_OK(co_await openWriter(meta, inode.id, other));
      CloseReq otherClose(SUPER_USER, inode.id, other, false, {}, {});
      otherClose.client = other.client;
      auto closed = co_await meta.close(otherClose);
      CO_ASSERT_OK(closed);
      CO_ASSERT_TRUE(closed->stat.hasLazyEof());
      CO_ASSERT_EQ(closed->stat.asFile().length, 100);
      CO_ASSERT_SESSION_CNTS(1);

      if (storageDown) {
        co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001),
                                                      makeError(StorageClientCode::kChecksumMismatch));
      }
      CloseReq cleanup(SUPER_USER, inode.id, session, false, {}, {});
      cleanup.pruneSession = true;
      closed = co_await meta.close(cleanup);
      co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001), Void{});
      CO_ASSERT_OK(closed);
      CO_ASSERT_SESSION_CNTS(0);
      // The DataSyncs that acknowledged this length carried its write time.
      CO_ASSERT_EQ(closed->stat.mtime, inode.mtime);
      CO_ASSERT_EQ(closed->stat.hasLazyEof(), storageDown);
      CO_ASSERT_EQ(closed->stat.asFile().length, storageDown ? 100 : 200);
      auto persisted = co_await meta.stat(StatReq(SUPER_USER, inode.id, AtFlags()));
      CO_ASSERT_OK(persisted);
      CO_ASSERT_EQ(persisted->stat.hasLazyEof(), storageDown);
      CO_ASSERT_EQ(persisted->stat.asFile().getVersionedLength(),
                   (VersionedLength{storageDown ? 100u : 200u, inode.asFile().truncateVer}));
    }
  }());
}

// A truncate target at or above a lazy anchor needs no full query. Past the anchor's
// chunk it is nondecreasing; inside it, only that chunk's tail can hold a write
// acknowledged above the target. A target below the anchor is a shrink as before.
TEST_F(TestDataSync, TruncateAgainstLazyAnchorReadsAtMostTheTail) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    // Chunk zero lives on the first chain, chunk one on the second.
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001), flat::ChainId(100002)});
    struct Case {
      uint64_t target;
      bool tailReadable;               // whether the anchor's chunk can be read
      std::optional<uint64_t> length;  // published length, nullopt if a full query is needed
    };
    // The anchor is 200 and the acknowledged EOF 300, both in chunk zero. The second
    // chain always fails, so any full query does.
    for (auto [target, tailReadable, length] : {Case{8192, false, 8192},
                                                Case{4097, false, 4097},
                                                Case{4096, true, 4096},
                                                Case{1000, true, 1000},
                                                Case{250, true, 300},
                                                Case{200, true, 300},
                                                Case{100, true, std::nullopt}}) {
      SCOPED_TRACE(target);
      const auto name = fmt::format("lazy-truncate-{}", target);
      auto activated = co_await createLazy(meta, storage, name.c_str(), layout, 200);
      CO_ASSERT_OK(activated);
      Inode inode = *activated;
      co_await randomWrite(meta, storage, inode, 200, 100);
      auto deferred = co_await meta.sync(lazyRequest(inode, 300));
      CO_ASSERT_OK(deferred);
      CO_ASSERT_TRUE(deferred->stat.hasLazyEof());

      SyncReq truncate(SUPER_USER, inode.id, true, {}, {}, true);
      truncate.truncateHint = VersionedLength{target, inode.asFile().truncateVer};
      const auto failure = makeError(StorageClientCode::kChecksumMismatch);
      co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100002), failure);
      if (!tailReadable) co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001), failure);
      auto result = co_await meta.sync(truncate);
      co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001), Void{});
      co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100002), Void{});
      if (!length) {
        CO_ASSERT_ERROR(result, StorageClientCode::kChecksumMismatch);
        continue;
      }
      CO_ASSERT_OK(result);
      CO_ASSERT_FALSE(result->stat.hasLazyEof());
      CO_ASSERT_EQ(result->stat.asFile().getVersionedLength(),
                   (VersionedLength{*length, inode.asFile().truncateVer + 1}));
    }
  }());
}

TEST_F(TestDataSync, TruncateAndStorageDiscoveredShrinkClearLazyEof) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    for (bool explicitTruncate : {false, true}) {
      auto activated =
          co_await createLazy(meta, storage, explicitTruncate ? "explicit-shrink" : "queried-shrink", layout, 200);
      CO_ASSERT_OK(activated);
      Inode inode = *activated;
      auto routing = storage.getMgmtdClient().getRoutingInfo();
      auto rawRouting = routing->raw();
      const auto user = SUPER_USER;
      FileOperation fop(storage, *rawRouting, user, inode);
      CO_ASSERT_OK(co_await fop.truncateChunk(50));
      auto req = lazyRequest(inode, 50);
      req.lengthHint.reset();
      if (explicitTruncate) {
        req.dataSync = false;
        req.allowLazyEof = false;
        req.truncated = true;
      }
      auto shortened = co_await meta.sync(req);
      CO_ASSERT_OK(shortened);
      CO_ASSERT_FALSE(shortened->stat.hasLazyEof());
      CO_ASSERT_EQ(shortened->stat.asFile().length, 50);
      CO_ASSERT_EQ(shortened->stat.asFile().truncateVer, inode.asFile().truncateVer + 1);
      auto persisted = co_await meta.stat(statRequest(inode.id));
      CO_ASSERT_OK(persisted);
      CO_ASSERT_FALSE(persisted->stat.hasLazyEof());
      CO_ASSERT_EQ(persisted->stat.asFile().getVersionedLength(), shortened->stat.asFile().getVersionedLength());
    }
  }());
}

// An EOF acknowledged without a write stays in the anchor's chunk, so the tail of
// max(anchor, hint) covers it, whatever the order in which requests arrive.
TEST_F(TestDataSync, DelayedSyncsDoNotRegressAcknowledgedLazyEof) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001), flat::ChainId(100002)});
    for (auto [close, crossedChunk] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}}) {
      const auto name = fmt::format("delayed-{}-{}", close, crossedChunk);
      auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
      auto activated = co_await createLazy(meta, storage, name.c_str(), layout, 100, session);
      CO_ASSERT_OK(activated);
      Inode inode = *activated;
      co_await randomWrite(meta, storage, inode, 100, 100);
      // Capture an older full publication at hint 200, but do not execute it yet.
      auto oldSync = lazyRequest(inode, 200);
      oldSync.dataSync = false;
      oldSync.allowLazyEof = false;
      CloseReq oldClose(SUPER_USER, inode.id, session, true, oldSync.atime, oldSync.mtime);
      oldClose.lengthHint = oldSync.lengthHint;

      const uint64_t newerEof = crossedChunk ? 5000 : 300;
      co_await randomWrite(meta, storage, inode, 200, newerEof - 200);
      auto newer = co_await meta.sync(lazyRequest(inode, newerEof));
      CO_ASSERT_OK(newer);
      CO_ASSERT_TRUE(newer->stat.hasLazyEof());
      CO_ASSERT_EQ(newer->stat.asFile().length, newerEof);
      CO_ASSERT_EQ(newer->timesCommitted, crossedChunk);
      auto anchor = co_await meta.stat(statRequest(inode.id));
      CO_ASSERT_OK(anchor);
      CO_ASSERT_EQ(anchor->stat.asFile().length, crossedChunk ? newerEof : 100);
      // A full query, or a probe of the old hint's chunk, would fail here.
      if (crossedChunk) {
        co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001),
                                                      makeError(StorageClientCode::kChecksumMismatch));
      }
      auto result = close ? (co_await meta.close(oldClose)).then([](const auto &rsp) { return rsp.stat; })
                          : (co_await meta.sync(oldSync)).then([](const auto &rsp) { return rsp.stat; });
      CO_ASSERT_OK(result);
      CO_ASSERT_FALSE(result->hasLazyEof());
      CO_ASSERT_EQ(result->asFile().getVersionedLength(), (VersionedLength{newerEof, inode.asFile().truncateVer}));
      auto persisted = co_await meta.stat(statRequest(inode.id));
      CO_ASSERT_OK(persisted);
      CO_ASSERT_EQ(persisted->stat.asFile().length, newerEof);
      if (crossedChunk) co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001), Void{});
    }
  }());
}

// Without a usable hint the tail is unknown and the full length is queried.
TEST_F(TestDataSync, MaterializationWithoutHintQueriesFullLength) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001), flat::ChainId(100002)});
    auto activated = co_await createLazy(meta, storage, "materialize-no-hint", layout, 100);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;
    co_await randomWrite(meta, storage, inode, 4096, 37);
    auto req = lazyRequest(inode, 0);
    req.lengthHint.reset();
    req.dataSync = false;
    req.allowLazyEof = false;
    // The anchor's chunk lives on a healthy chain, but EOF moved to chunk one:
    // only a full query, which reaches the failing chain, can find it.
    co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100002),
                                                  makeError(StorageClientCode::kChecksumMismatch));
    CO_ASSERT_ERROR(co_await meta.sync(req), StorageClientCode::kChecksumMismatch);
    co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100002), Void{});
    auto synced = co_await meta.sync(req);
    CO_ASSERT_OK(synced);
    CO_ASSERT_FALSE(synced->stat.hasLazyEof());
    CO_ASSERT_EQ(synced->stat.asFile().length, 4133);
  }());
}

// The ordinary hint rule covers a delayed pre-truncate hint that does not exceed
// the current length. On a lazy file it is likewise a lower bound within the
// anchor: the holder keeps deferring, and anyone else only probes the tail chunk.
TEST_F(TestDataSync, StaleVersionHintWithinAnchorNeedsNoFullQuery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001), flat::ChainId(100002)});
    auto activated = co_await createLazy(meta, storage, "stale-version-hint", layout, 200);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;
    const auto oldVer = inode.asFile().truncateVer;

    // A truncate advances the version; later growth re-enters lazy EOF with its
    // anchor in chunk one, which lives on the second chain.
    {
      auto routing = storage.getMgmtdClient().getRoutingInfo();
      auto rawRouting = routing->raw();
      const auto user = SUPER_USER;
      FileOperation fop(storage, *rawRouting, user, inode);
      CO_ASSERT_OK(co_await fop.truncateChunk(100));
    }
    auto truncated = co_await meta.sync(SyncReq(SUPER_USER, inode.id, true, {}, {}, true));
    CO_ASSERT_OK(truncated);
    CO_ASSERT_EQ(truncated->stat.asFile().getVersionedLength(), (VersionedLength{100, oldVer + 1}));
    inode = truncated->stat;
    co_await randomWrite(meta, storage, inode, 100, 4900);
    auto lazy = co_await meta.sync(lazyRequest(inode, 5000));
    CO_ASSERT_OK(lazy);
    CO_ASSERT_TRUE(lazy->stat.hasLazyEof());
    inode = lazy->stat;

    // A full query would reach the failing first chain.
    co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001),
                                                  makeError(StorageClientCode::kChecksumMismatch));
    auto stale = lazyRequest(inode, 0);
    stale.lengthHint = VersionedLength{50, oldVer};
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(stale);
    BatchedOp batch(cluster.meta().getStore(), inode.id);
    batch.add(waiter);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(txn.sets, 0);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    auto deferred = waiter.getResult();
    CO_ASSERT_OK(deferred);
    CO_ASSERT_TRUE(deferred->stat.hasLazyEof());
    CO_ASSERT_FALSE(deferred->timesCommitted);
    CO_ASSERT_EQ(deferred->stat.asFile().getVersionedLength(), inode.asFile().getVersionedLength());

    stale.uuid = Uuid::random();
    stale.dataSync = false;
    stale.allowLazyEof = false;
    auto published = co_await meta.sync(stale);
    CO_ASSERT_OK(published);
    CO_ASSERT_FALSE(published->stat.hasLazyEof());
    CO_ASSERT_EQ(published->stat.asFile().getVersionedLength(), (VersionedLength{5000, oldVer + 1}));
    co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001), Void{});
  }());
}

// A tail no longer reaching the anchor was cut by a truncate Meta has not seen yet.
// The publication keeps the known length, as without lazy EOF, and leaves the full
// query to that truncate's own sync.
TEST_F(TestDataSync, ShortTailPublishesKnownLengthWithoutFullQuery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001), flat::ChainId(100002)});
    auto activated = co_await createLazy(meta, storage, "short-tail", layout, 200);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;

    auto routing = storage.getMgmtdClient().getRoutingInfo();
    auto rawRouting = routing->raw();
    const auto user = SUPER_USER;
    FileOperation fop(storage, *rawRouting, user, inode);
    CO_ASSERT_OK(co_await fop.truncateChunk(50));

    // The tail chunk is on the first chain; a full query would reach the second.
    co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100002),
                                                  makeError(StorageClientCode::kChecksumMismatch));
    auto req = lazyRequest(inode, 200);
    req.dataSync = false;
    req.allowLazyEof = false;
    auto published = co_await meta.sync(req);
    co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100002), Void{});
    CO_ASSERT_OK(published);
    CO_ASSERT_FALSE(published->stat.hasLazyEof());
    CO_ASSERT_EQ(published->stat.asFile().getVersionedLength(), inode.asFile().getVersionedLength());

    // The truncate's own sync shrinks the published length, so it queries storage.
    SyncReq truncate(SUPER_USER, inode.id, true, {}, {}, true);
    truncate.truncateHint = VersionedLength{50, inode.asFile().truncateVer};
    auto truncated = co_await meta.sync(truncate);
    CO_ASSERT_OK(truncated);
    CO_ASSERT_EQ(truncated->stat.asFile().getVersionedLength(), (VersionedLength{50, inode.asFile().truncateVer + 1}));
  }());
}

// Lazy EOF needs no sole writer: a hint is a lower bound of written data, whoever
// sends it. Another write session neither publishes the file nor stops deferral.
TEST_F(TestDataSync, LazyEofNeedsNoSoleWriter) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto activated = co_await createLazy(meta, storage, "any-writer", layout, 100);
    CO_ASSERT_OK(activated);
    Inode inode = *activated;
    CO_ASSERT_FALSE(inode.asFile().exclusiveWriteToken);

    auto other = MetaTestHelper::randomSession();
    auto opened = co_await openWriter(meta, inode.id, other);
    CO_ASSERT_OK(opened);
    CO_ASSERT_TRUE(opened->stat.hasLazyEof());
    co_await randomWrite(meta, storage, inode, 100, 100);
    auto second = lazyRequest(inode, 200);
    second.client = other.client;
    auto deferred = co_await meta.sync(second);
    CO_ASSERT_OK(deferred);
    CO_ASSERT_TRUE(deferred->stat.hasLazyEof());
    CO_ASSERT_FALSE(deferred->timesCommitted);
    CO_ASSERT_EQ(deferred->stat.asFile().length, 200);
    auto persisted = co_await meta.stat(statRequest(inode.id));
    CO_ASSERT_OK(persisted);
    CO_ASSERT_EQ(persisted->stat.asFile().length, 100);

    // The first writer's older hint is covered by the same tail chunk.
    auto full = lazyRequest(inode, 100);
    full.dataSync = false;
    full.allowLazyEof = false;
    auto published = co_await meta.sync(full);
    CO_ASSERT_OK(published);
    CO_ASSERT_FALSE(published->stat.hasLazyEof());
    CO_ASSERT_EQ(published->stat.asFile().length, 200);
  }());
}

// Without a usable hint the length is queried anyway, so the file does not turn lazy.
TEST_F(TestDataSync, LazyEofNeedsUsableHint) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto created = co_await createWritable(meta, "lazy-no-hint", layout);
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    for (uint64_t end : {100u, 200u}) {
      co_await randomWrite(meta, storage, inode, end - 100, 100);
      auto req = lazyRequest(inode, end);
      req.lengthHint.reset();
      auto synced = co_await meta.sync(req);
      CO_ASSERT_OK(synced);
      CO_ASSERT_FALSE(synced->stat.hasLazyEof());
      CO_ASSERT_TRUE(synced->timesCommitted);
      CO_ASSERT_EQ(synced->stat.asFile().length, end);
      inode = synced->stat;
    }
  }());
}

// Without the Meta switch the permission is ignored and the length is published.
TEST_F(TestDataSync, LazyEofSwitchDefaultsOff) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config disabled;
    disabled.set_num_meta(1);
    disabled.mock_meta().set_dynamic_stripe(false);
    CO_ASSERT_FALSE(disabled.mock_meta().lazy_eof());
    auto cluster = createMockCluster(disabled);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto created = co_await createWritable(meta, "switch-off", layout);
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    co_await randomWrite(meta, storage, inode, 0, 100);
    auto synced = co_await meta.sync(lazyRequest(inode, 100));
    CO_ASSERT_OK(synced);
    CO_ASSERT_FALSE(synced->stat.hasLazyEof());
    CO_ASSERT_TRUE(synced->timesCommitted);
    CO_ASSERT_EQ(synced->stat.asFile().length, 100);
  }());
}

// For now only an O_TRUNC open is granted the credential. Its holder serializes its
// truncates with its own writes, and no other writer opened since the grant, so any
// truncate target is trusted without a query. (TestTruncateSyncHint covers the
// zero-length completion and the revocation rules.)
TEST_F(TestDataSync, CredentialHolderTruncateSkipsLengthQuery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    auto created = co_await meta.create({SUPER_USER, PathAt("holder-truncate"), {}, O_EXCL, p644, layout});
    CO_ASSERT_OK(created);
    Inode inode = created->stat;
    co_await randomWrite(meta, storage, inode, 0, 8192);
    auto published = co_await meta.sync(request(inode, 8192));
    CO_ASSERT_OK(published);
    inode = published->stat;

    // The first write session is granted the credential when it opens with O_TRUNC.
    CO_ASSERT_FALSE(inode.asFile().exclusiveWriteToken);
    auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
    auto opened = co_await openWriter(meta, inode.id, session, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(opened);
    const auto token = opened->stat.asFile().exclusiveWriteToken;
    CO_ASSERT_TRUE(token.has_value());
    CO_ASSERT_EQ(opened->exclusiveWriteToken, token);

    // Without the credential first: its shrink must not have changed anything.
    for (bool holder : {false, true}) {
      SCOPED_TRACE(holder);
      SyncReq truncate(SUPER_USER, inode.id, true, {}, {}, true);
      truncate.truncateHint = VersionedLength{1000, inode.asFile().truncateVer};
      if (holder) truncate.exclusiveWriteToken = token;
      // A shrink without the credential has to query storage, which fails here.
      co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001),
                                                    makeError(StorageClientCode::kChecksumMismatch));
      auto result = co_await meta.sync(truncate);
      co_await inMemory(storage).injectErrorOnChain(flat::ChainId(100001), Void{});
      if (!holder) {
        CO_ASSERT_ERROR(result, StorageClientCode::kChecksumMismatch);
        continue;
      }
      CO_ASSERT_OK(result);
      CO_ASSERT_EQ(result->stat.asFile().getVersionedLength(), (VersionedLength{1000, inode.asFile().truncateVer + 1}));
      CO_ASSERT_EQ(result->stat.asFile().exclusiveWriteToken, token);
    }

    // Any later writable open ends the grant, even an O_TRUNC reopen of the holder's
    // own session: its other handles may be writing.
    auto reopened = co_await openWriter(meta, inode.id, session, O_RDWR | O_TRUNC);
    CO_ASSERT_OK(reopened);
    CO_ASSERT_FALSE(reopened->exclusiveWriteToken);
    CO_ASSERT_FALSE(reopened->stat.asFile().exclusiveWriteToken);
  }());
}

struct LegacySyncRsp : RspBase {
  SERDE_STRUCT_FIELD(_unused, uint32_t(0));
  SERDE_STRUCT_FIELD(stat, Inode());
};

TEST(TestDataSyncProtocol, LegacyResponsesAcknowledgeTimesAndPartialResponsesRoundTrip) {
  LegacySyncRsp legacy;
  legacy.stat = Inode(InodeId(100), InodeData{File{}});
  SyncRsp decoded;
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(legacy)));
  EXPECT_TRUE(decoded.timesCommitted);
  SyncRsp partial(legacy.stat, false);
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(partial)));
  EXPECT_FALSE(decoded.timesCommitted);
  LegacySyncRsp oldClient;
  ASSERT_TRUE(serde::deserialize(oldClient, serde::serialize(partial)));
  EXPECT_EQ(oldClient.stat, partial.stat);

  SyncReq req(SUPER_USER, InodeId(100), false, {}, {});
  req.dataSync = true;
  EXPECT_TRUE(req.valid().hasError());
  req.updateLength = true;
  EXPECT_TRUE(req.valid());
  req.truncated = true;
  EXPECT_TRUE(req.valid().hasError());
}

// CloseReq as on main, before the writer credential was appended.
struct MainCloseReq : ReqBase {
  SERDE_STRUCT_FIELD(inode, InodeId());
  SERDE_STRUCT_FIELD(session, std::optional<SessionInfo>());
  SERDE_STRUCT_FIELD(updateLength, false);
  SERDE_STRUCT_FIELD(atime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(mtime, std::optional<UtcTime>());
  SERDE_STRUCT_FIELD(lengthHint, std::optional<VersionedLength>());
  SERDE_STRUCT_FIELD(timeNeutral, false);
};

TEST(TestDataSyncProtocol, CloseCredentialIsAppendedAndOptional) {
  CloseReq req(SUPER_USER, InodeId(100), MetaTestHelper::randomSession(), true, {}, {});
  req.lengthHint = VersionedLength{4096, 0};
  ASSERT_TRUE(req.valid());
  req.exclusiveWriteToken = Uuid::zero();
  EXPECT_TRUE(req.valid().hasError());
  req.exclusiveWriteToken = Uuid::random();
  ASSERT_TRUE(req.valid());

  // An older server drops the credential; an older client sends none.
  MainCloseReq oldReader;
  ASSERT_TRUE(serde::deserialize(oldReader, serde::serialize(req)));
  EXPECT_EQ(oldReader.inode, req.inode);
  EXPECT_EQ(oldReader.lengthHint, req.lengthHint);
  CloseReq decoded;
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(oldReader)));
  EXPECT_FALSE(decoded.exclusiveWriteToken);
  ASSERT_TRUE(serde::deserialize(decoded, serde::serialize(req)));
  EXPECT_EQ(decoded.exclusiveWriteToken, req.exclusiveWriteToken);
}

TEST_F(TestDataSync, InvalidCompanionDoesNotForceWrite) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createMockCluster(config());
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, PathAt("invalid-companion"), {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    auto req = request(created->stat, 0);
    auto invalid = req;
    invalid.dataSync = false;
    invalid.timeNeutral = true;  // Invalid together with mtime.
    invalid.uuid = Uuid::random();
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req), bad(invalid);
    BatchedOp batch(cluster.meta().getStore(), req.inode);
    batch.add(waiter);
    batch.add(bad);
    auto txn = transaction();
    auto result = co_await batch.run(txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(txn.sets, 0);
    CO_ASSERT_OK(co_await txn.commit());
    batch.finish(result);
    CO_ASSERT_TRUE(bad.getResult().hasError());
    CO_ASSERT_FALSE(waiter.getResult()->timesCommitted);
    CO_ASSERT_EQ(waiter.getResult()->stat.mtime, created->stat.mtime);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
