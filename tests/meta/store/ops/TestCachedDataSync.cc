#include <array>
#include <deque>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <memory>
#include <thread>

#include "common/utils/CPUExecutorGroup.h"
#include "meta/components/Distributor.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta/store/ops/CachedOpTestBase.h"

namespace hf3fs::meta::server {
namespace {

// Count business transactions on the test thread, excluding the distributor's
// background heartbeat. A hit creating no transaction cannot issue a get/GRV.
class DataSyncCountingEngine : public kv::IKVEngine {
 public:
  explicit DataSyncCountingEngine(std::shared_ptr<kv::IKVEngine> base)
      : base_(std::move(base)),
        thread_(std::this_thread::get_id()) {}

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    if (std::this_thread::get_id() == thread_) ++transactions;
    return base_->createReadonlyTransaction();
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    if (std::this_thread::get_id() == thread_) ++transactions;
    return base_->createReadWriteTransaction();
  }
  size_t transactions = 0;

 private:
  std::shared_ptr<kv::IKVEngine> base_;
  std::thread::id thread_;
};

template <typename KV>
class TestCachedDataSync : public CachedOpTestBase<KV> {
 protected:
  void SetUp() override {
    CachedOpTestBase<KV>::SetUp();
    this->config_.set_num_meta(1);
    this->config_.mock_meta().set_dynamic_stripe(false);
    this->config_.mock_meta().set_lazy_eof(true);
  }

  static SyncReq request(const Inode &inode, uint64_t length, bool lazy = false) {
    SyncReq req(SUPER_USER,
                inode.id,
                true,
                inode.atime + 1_us,
                std::max(inode.mtime, inode.ctime) + 10_us,
                false,
                VersionedLength{length, inode.asFile().truncateVer});
    req.dataSync = true;
    req.allowLazyEof = lazy;
    req.clientFeatures = kSupportedClientFeatures;
    return req;
  }

  CoTryTask<void> warm(InodeId id) {
    auto txn = this->kvEngine()->createReadonlyTransaction();
    auto loaded = co_await this->stack_.metaCache->inode(*txn, id);
    CO_RETURN_ON_ERROR(loaded);
    if (!loaded->value) co_return makeError(MetaCode::kNotFound);
    co_return Void{};
  }
};

TYPED_TEST_SUITE(TestCachedDataSync, CachedOpTestTypes);

TYPED_TEST(TestCachedDataSync, WarmHitSkipsBusinessTransactionAndKeepsReplaySemantics) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto counted = std::make_shared<DataSyncCountingEngine>(this->cacheAware_);
    auto cluster = MockCluster::create(counted, this->config_, this->stack_.metaCache);
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "cached-sync", {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await this->warm(created->stat.id));
    auto req = this->request(created->stat, 0);
    auto transactions = counted->transactions;
    auto reads = this->directory_.reads.load();
    auto synced = co_await meta.sync(req);
    CO_ASSERT_OK(synced);
    EXPECT_EQ(counted->transactions, transactions);
    EXPECT_EQ(this->directory_.reads - reads, 1);
    EXPECT_FALSE(synced->timesCommitted);
    EXPECT_EQ(synced->stat, created->stat);

    reads = this->directory_.reads.load();
    auto replayed = co_await meta.sync(req);
    CO_ASSERT_OK(replayed);
    EXPECT_EQ(counted->transactions, transactions);
    EXPECT_EQ(this->directory_.reads, reads);
    EXPECT_TRUE(serde::equals(*replayed, *synced));

    req.uuid = Uuid::random();
    req.atime.reset();
    req.mtime.reset();
    auto noTimes = co_await meta.sync(req);
    CO_ASSERT_OK(noTimes);
    EXPECT_TRUE(noTimes->timesCommitted);
    EXPECT_EQ(counted->transactions, transactions);
    EXPECT_EQ(this->directory_.reads - reads, 1);
  }());
}

TYPED_TEST(TestCachedDataSync, ColdNoopFillsCacheAndGrowthSkipsSpeculativeValidation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto counted = std::make_shared<DataSyncCountingEngine>(this->cacheAware_);
    auto cluster = MockCluster::create(counted, this->config_, this->stack_.metaCache);
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "cold-sync", {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    const std::array keys{Inode::packKey(created->stat.id)};
    this->stack_.metaCache->erase(keys);
    auto req = this->request(created->stat, 0);
    auto reads = this->directory_.reads.load();
    const auto transactions = counted->transactions;
    auto cold = co_await meta.sync(req);
    CO_ASSERT_OK(cold);
    EXPECT_EQ(counted->transactions, transactions + 1);
    EXPECT_EQ(this->directory_.reads, reads);
    EXPECT_FALSE(cold->timesCommitted);

    req.uuid = Uuid::random();
    auto warm = co_await meta.sync(req);
    CO_ASSERT_OK(warm);
    EXPECT_EQ(counted->transactions, transactions + 1);
    EXPECT_EQ(this->directory_.reads - reads, 1);

    // The local value proves this request needs a write, so it must not spend
    // a directory read before going through the ordinary transaction.
    req = this->request(created->stat, 100);
    reads = this->directory_.reads.load();
    auto grown = co_await meta.sync(req);
    CO_ASSERT_OK(grown);
    EXPECT_EQ(counted->transactions, transactions + 2);
    EXPECT_EQ(this->directory_.reads, reads);
    EXPECT_EQ(grown->stat.asFile().length, 100);
    EXPECT_TRUE(grown->timesCommitted);
  }());
}

TYPED_TEST(TestCachedDataSync, LazyAcknowledgementNeverReplacesCachedAnchor) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    const auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
    auto created = co_await meta.create({SUPER_USER, "lazy-cached-sync", session, O_RDWR | O_EXCL, p644, layout});
    CO_ASSERT_OK(created);
    co_await randomWrite(meta, storage, created->stat, 0, 100);
    auto activated = co_await meta.sync(this->request(created->stat, 100, true));
    CO_ASSERT_OK(activated);
    CO_ASSERT_TRUE(activated->stat.hasLazyEof());
    CO_ASSERT_OK(co_await this->warm(created->stat.id));

    co_await randomWrite(meta, storage, activated->stat, 100, 100);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(this->request(activated->stat, 200, true));
    BatchedOp batch(cluster.meta().getStore(), created->stat.id);
    batch.add(waiter);
    auto reads = this->directory_.reads.load();
    auto cached = co_await batch.tryCachedDataSync(*this->stack_.metaCache, *this->cacheAware_);
    CO_ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(this->directory_.reads - reads, 1);
    EXPECT_EQ(cached->asFile().length, 200);
    batch.finish(*cached);
    CO_ASSERT_OK(waiter.getResult());
    EXPECT_FALSE(waiter.getResult()->timesCommitted);

    auto persisted = co_await this->cached(created->stat.id);
    CO_ASSERT_TRUE(persisted.has_value());
    EXPECT_EQ(persisted->asFile().length, 100);
    EXPECT_TRUE(persisted->hasLazyEof());

    // Crossing the anchor chunk requires a write and rejects locally.
    BatchedOp::Waiter<SyncReq, SyncRsp> crossing(this->request(*persisted, 4097, true));
    BatchedOp next(cluster.meta().getStore(), created->stat.id);
    next.add(crossing);
    reads = this->directory_.reads.load();
    EXPECT_FALSE((co_await next.tryCachedDataSync(*this->stack_.metaCache, *this->cacheAware_)).has_value());
    EXPECT_EQ(this->directory_.reads, reads);
  }());
}

// A lazy acknowledgement is only good on the server that owns the inode: the
// owner's serial batches are what order it before the EOF's publication. A
// length the anchor already covers is committed state and needs no owner.
TYPED_TEST(TestCachedDataSync, LazyAcknowledgementNeedsOwnership) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto counted = std::make_shared<DataSyncCountingEngine>(this->cacheAware_);
    auto cluster = MockCluster::create(counted, this->config_, this->stack_.metaCache);
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    const auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
    auto created = co_await meta.create({SUPER_USER, "lazy-owned-sync", session, O_RDWR | O_EXCL, p644, layout});
    CO_ASSERT_OK(created);
    co_await randomWrite(meta, storage, created->stat, 0, 100);
    auto activated = co_await meta.sync(this->request(created->stat, 100, true));
    CO_ASSERT_OK(activated);
    CO_ASSERT_TRUE(activated->stat.hasLazyEof());
    CO_ASSERT_OK(co_await this->warm(created->stat.id));
    const auto &anchor = activated->stat;

    // What one batch cost, and the length it acknowledged from the cache.
    struct Outcome {
      std::optional<uint64_t> length;
      size_t transactions, reads;
      int64_t fast, slow;
      bool operator==(const Outcome &) const = default;
    };
    auto attempt = [&](uint64_t hint) -> CoTask<Outcome> {
      BatchedOp::Waiter<SyncReq, SyncRsp> waiter(this->request(anchor, hint, true));
      BatchedOp batch(cluster.meta().getStore(), anchor.id);
      batch.add(waiter);
      const auto transactions = counted->transactions;
      const auto reads = this->directory_.reads.load();
      CollectedSamples drained;
      auto cached = co_await batch.tryCachedDataSync(*this->stack_.metaCache, *counted);
      CollectedSamples samples;
      co_return Outcome{cached ? std::optional(cached->asFile().length) : std::nullopt,
                        counted->transactions - transactions,
                        this->directory_.reads.load() - reads,
                        samples.sumInstance("meta_cache.inode_access", "data_sync", "hit"),
                        samples.sumInstance("meta_cache.inode_access", "data_sync") -
                            samples.sumInstance("meta_cache.inode_access", "data_sync", "hit")};
    };

    // The owner pays one version read for the promise, none for committed state.
    EXPECT_EQ(co_await attempt(200), (Outcome{200, 1, 1, 1, 0}));
    EXPECT_EQ(co_await attempt(100), (Outcome{100, 0, 1, 1, 0}));

    // Let another server take the inode. Membership is rendezvous hashed, so
    // the joiner has to outweigh the current owner.
    const auto owner = cluster.meta().getDistributor().getServer(anchor.id);
    flat::NodeId node(5000);
    while (Weight::select({owner, node}, anchor.id) == owner) node = flat::NodeId(node + 1);
    Distributor::Config config;
    // Heap-allocated: CPUExecutorGroup is over-aligned, and folly allocates coroutine frames with only the
    // default new alignment, so a local here would be misaligned.
    auto exec = std::make_unique<CPUExecutorGroup>(1, "joiner");
    Distributor joiner(config, node, this->cacheAware_);
    joiner.start(*exec);

    // Whether or not this server has noticed yet, it finds the inode gone
    // before it validates the copy, so no directory read is issued; the
    // transaction path reports that.
    EXPECT_EQ(co_await attempt(200), (Outcome{std::nullopt, 1, 0, 0, 1}));
    EXPECT_EQ(co_await attempt(100), (Outcome{100, 0, 1, 1, 0}));

    joiner.stopAndJoin();
    exec->join();
  }());
}

// A batch is answered from the cache only when every request agrees that
// nothing persistent changes; any other candidate is refused before validation.
TYPED_TEST(TestCachedDataSync, LazyCandidatesNeedingPublicationOrAHintAreRefusedLocally) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto &storage = cluster.meta().getStorageClient();
    const auto layout = Layout::newChainList(4096, {flat::ChainId(100001)});
    const auto session = SessionInfo(*ReqBase::currentClientId(), Uuid::random());
    auto created = co_await meta.create({SUPER_USER, "lazy-refused", session, O_RDWR | O_EXCL, p644, layout});
    CO_ASSERT_OK(created);
    co_await randomWrite(meta, storage, created->stat, 0, 100);
    auto activated = co_await meta.sync(this->request(created->stat, 100, true));
    CO_ASSERT_OK(activated);
    CO_ASSERT_TRUE(activated->stat.hasLazyEof());
    CO_ASSERT_OK(co_await this->warm(created->stat.id));
    const auto &anchor = activated->stat;

    // The acknowledged length of a batch, if it was answered from the cache,
    // and the directory reads that took.
    auto attempt = [&](std::vector<SyncReq> requests) -> CoTask<std::pair<std::optional<uint64_t>, size_t>> {
      std::deque<BatchedOp::Waiter<SyncReq, SyncRsp>> waiters;
      BatchedOp batch(cluster.meta().getStore(), anchor.id);
      for (auto &request : requests) batch.add(waiters.emplace_back(std::move(request)));
      const auto reads = this->directory_.reads.load();
      auto cached = co_await batch.tryCachedDataSync(*this->stack_.metaCache, *this->cacheAware_);
      std::optional<uint64_t> length;
      if (cached) {
        batch.finish(*cached);
        for (auto &waiter : waiters) {
          EXPECT_TRUE(waiter.getResult().hasValue());
          EXPECT_EQ(waiter.getResult()->stat.asFile().length, cached->asFile().length);
        }
        length = cached->asFile().length;
      }
      co_return std::pair(length, this->directory_.reads.load() - reads);
    };
    const auto refused = std::pair(std::optional<uint64_t>(), size_t(0));

    // Merged hints inside the anchor's chunk: one validation answers them all.
    EXPECT_EQ(co_await attempt({this->request(anchor, 150, true), this->request(anchor, 120, true)}),
              std::pair(std::optional<uint64_t>(150), size_t(1)));
    // One request that does not allow a lazy EOF makes the batch publish it.
    EXPECT_EQ(co_await attempt({this->request(anchor, 150, true), this->request(anchor, 120, false)}), refused);
    // Without a hint the length has to be queried.
    auto unhinted = this->request(anchor, 150, true);
    unhinted.lengthHint.reset();
    EXPECT_EQ(co_await attempt({unhinted}), refused);
    // A hint past the cached truncate version: this copy is behind.
    auto newer = anchor;
    newer.asFile().truncateVer += 1;
    EXPECT_EQ(co_await attempt({this->request(newer, 150, true)}), refused);
    // Once lazy EOF is switched off, the next DataSync publishes the anchor.
    this->config_.mock_meta().set_lazy_eof(false);
    EXPECT_EQ(co_await attempt({this->request(anchor, 150, true)}), refused);
    this->config_.mock_meta().set_lazy_eof(true);
    this->config_.mock_meta().set_ingore_length_hint(true);
    EXPECT_EQ(co_await attempt({this->request(anchor, 150, true)}), refused);
    this->config_.mock_meta().set_ingore_length_hint(false);
  }());
}

// A copy that another node has overwritten is dropped after one validation;
// the transaction then answers and warms the cache for the next DataSync.
TYPED_TEST(TestCachedDataSync, StaleCandidateFallsBackAndTheSwitchAndAdmissionChecksApply) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto counted = std::make_shared<DataSyncCountingEngine>(this->cacheAware_);
    auto cluster = MockCluster::create(counted, this->config_, this->stack_.metaCache);
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "stale-sync", {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await this->warm(created->stat.id));

    MetaCache remoteCache(*this->stack_.validator, TestCacheConfig(1 << 20, 1));
    CacheAwareKVEngine remote(this->kvEngine(), *this->stack_.writer, remoteCache);
    Inode changed(created->stat);
    changed.acl.perm = p700;
    auto write = remote.createReadWriteTransaction();
    CO_ASSERT_OK(co_await changed.store(*write));
    CO_ASSERT_OK(co_await write->commit());

    // What one DataSync cost: business transactions, directory reads, and the path taken.
    struct Cost {
      size_t transactions, reads;
      int64_t fast, slow;
      bool operator==(const Cost &) const = default;
    };
    auto sync = [&](Result<SyncRsp> &result) -> CoTask<Cost> {
      auto req = this->request(created->stat, 0);
      const auto transactions = counted->transactions;
      const auto reads = this->directory_.reads.load();
      CollectedSamples drained;
      result = co_await meta.sync(req);
      CollectedSamples samples;
      co_return Cost{counted->transactions - transactions,
                     this->directory_.reads.load() - reads,
                     samples.sumInstance("meta_cache.inode_access", "data_sync", "hit"),
                     samples.sumInstance("meta_cache.inode_access", "data_sync") -
                         samples.sumInstance("meta_cache.inode_access", "data_sync", "hit")};
    };
    Result<SyncRsp> result = makeError(StatusCode::kUnknown);

    EXPECT_EQ(co_await sync(result), (Cost{1, 1, 0, 1}));
    CO_ASSERT_OK(result);
    EXPECT_EQ(result->stat.acl.perm, p700);
    EXPECT_EQ(co_await sync(result), (Cost{0, 1, 1, 0}));
    CO_ASSERT_OK(result);
    EXPECT_EQ(result->stat.acl.perm, p700);

    auto &config = this->config_.mock_meta();
    SCOPE_EXIT {
      config.meta_cache().set_cached_data_sync(true);
      config.set_readonly(false);
      config.set_operation_timeout(5_s);
    };
    // Switched off, every DataSync runs its transaction and asks the directory nothing.
    config.meta_cache().set_cached_data_sync(false);
    EXPECT_EQ(co_await sync(result), (Cost{1, 0, 0, 0}));
    CO_ASSERT_OK(result);
    config.meta_cache().set_cached_data_sync(true);

    // The driver's admission checks come first: no cached answer in read-only
    // mode or past the deadline.
    config.set_readonly(true);
    EXPECT_EQ((co_await sync(result)).reads, 0);
    CO_ASSERT_ERROR(result, StatusCode::kReadOnlyMode);
    config.set_readonly(false);
    config.set_operation_timeout(1_ns);
    EXPECT_EQ((co_await sync(result)).reads, 0);
    CO_ASSERT_ERROR(result, MetaCode::kOperationTimeout);
  }());
}

TYPED_TEST(TestCachedDataSync, MixedBatchFallsBackAndCommitsOptionalTimes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "mixed-cached-sync", {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await this->warm(created->stat.id));
    auto req = this->request(created->stat, 0);
    BatchedOp::Waiter<SyncReq, SyncRsp> waiter(req);
    BatchedOp::Waiter<SetAttrReq, SetAttrRsp> setattr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(req.inode), AtFlags(), {}, {}, p777));
    BatchedOp batch(cluster.meta().getStore(), req.inode);
    batch.add(waiter);
    batch.add(setattr);
    const auto reads = this->directory_.reads.load();
    EXPECT_FALSE((co_await batch.tryCachedDataSync(*this->stack_.metaCache, *this->cacheAware_)).has_value());
    EXPECT_EQ(this->directory_.reads, reads);
    auto txn = this->cacheAware_->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);
    CO_ASSERT_OK(waiter.getResult());
    CO_ASSERT_OK(setattr.getResult());
    EXPECT_TRUE(waiter.getResult()->timesCommitted);
    EXPECT_EQ(waiter.getResult()->stat.mtime, *req.mtime);
    EXPECT_EQ(waiter.getResult()->stat.acl.perm, p777);
  }());
}

TYPED_TEST(TestCachedDataSync, LockedAndUnavailableFallbackCannotRefill) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "locked-cached-sync", {}, O_EXCL, p644});
    CO_ASSERT_OK(created);
    const auto bucket = meta_cache_directory::Dependency::point(Inode::packKey(created->stat.id)).bucket();
    for (const bool locked : {true, false}) {
      CO_ASSERT_OK(co_await this->warm(created->stat.id));
      BatchedOp::Waiter<SyncReq, SyncRsp> waiter(this->request(created->stat, 0));
      BatchedOp batch(cluster.meta().getStore(), created->stat.id);
      batch.add(waiter);
      const auto previous = this->directory_.word(bucket);
      if (locked)
        this->directory_.publish(bucket, meta_cache_directory::kLocked);
      else
        this->directory_.unavailable = true;
      auto cached = co_await batch.tryCachedDataSync(*this->stack_.metaCache, *this->cacheAware_);
      this->directory_.publish(bucket, previous);
      this->directory_.unavailable = false;
      CO_ASSERT_FALSE(cached.has_value());
      auto txn = this->cacheAware_->createReadWriteTransaction();
      auto result = co_await batch.run(*txn);
      CO_ASSERT_OK(result);
      EXPECT_FALSE(txn->cacheFillAllowed());
      EXPECT_FALSE((co_await this->cached(created->stat.id)).has_value());
      CO_ASSERT_OK(co_await txn->commit());
      batch.finish(result);
      CO_ASSERT_OK(waiter.getResult());
      EXPECT_FALSE(waiter.getResult()->timesCommitted);
    }
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
