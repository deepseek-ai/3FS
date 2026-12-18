#include <array>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/serde/Serde.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta/store/ops/CachedOpTestBase.h"

namespace hf3fs::meta::server {
namespace {

const MetaCache::Access kGetattr{MetaCache::Caller::Getattr, flat::Uid(0)};

template <typename KV>
class TestTransactionCache : public CachedOpTestBase<KV> {
 protected:
  CoTryTask<void> write(const Inode &inode) {
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await inode.store(*txn));
    co_return co_await txn->commit();
  }
  static uint64_t bucketOf(InodeId id) { return meta_cache_directory::Dependency::point(Inode::packKey(id)).bucket(); }
};
TYPED_TEST_SUITE(TestTransactionCache, CachedOpTestTypes);

TYPED_TEST(TestTransactionCache, OrdinaryPointReadsFillWithoutDirectoryValidation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto inode = this->file(InodeId(100001));
    auto writer = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*writer));
    CO_ASSERT_OK(co_await writer->commit());
    for (bool readonly : {false, true}) {
      for (bool snapshot : {false, true}) {
        this->erase(inode.id);
        const auto before = this->directory_.reads.load();
        std::unique_ptr<kv::IReadOnlyTransaction> txn =
            readonly ? this->cacheAware_->createReadonlyTransaction() : this->cacheAware_->createReadWriteTransaction();
        auto result = snapshot ? co_await Inode::snapshotLoad(*txn, inode.id) : co_await Inode::load(*txn, inode.id);
        CO_ASSERT_OK(result);
        CO_ASSERT_TRUE(result->has_value());
        EXPECT_EQ(this->directory_.reads.load(), before);
        auto hit = co_await this->cached(inode.id);
        CO_ASSERT_TRUE(hit.has_value());
        EXPECT_EQ(*hit, inode);
        EXPECT_EQ(this->directory_.reads.load(), before + 1);
      }
    }
  }());
}

TYPED_TEST(TestTransactionCache, EngineWithoutReadFillStillFillsCommits) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto background = this->cacheAware_->withoutReadFill();
    auto inode = this->file(InodeId(100004));
    CO_ASSERT_OK(co_await this->write(inode));
    for (bool readonly : {false, true}) {
      for (bool snapshot : {false, true}) {
        this->erase(inode.id);
        std::unique_ptr<kv::IReadOnlyTransaction> txn =
            readonly ? background->createReadonlyTransaction() : background->createReadWriteTransaction();
        auto result = snapshot ? co_await Inode::snapshotLoad(*txn, inode.id) : co_await Inode::load(*txn, inode.id);
        CO_ASSERT_OK(result);
        CO_ASSERT_TRUE(result->has_value());
        EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
      }
    }
    // Its writes are still tracked, and their committed values filled.
    inode.acl.perm = p700;
    auto txn = background->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    auto hit = co_await this->cached(inode.id);
    CO_ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->acl.perm, p700);
    this->expectFinished();
  }());
}

TYPED_TEST(TestTransactionCache, CommitFillsActualSnapshotAndDeleteDoesNotCacheMissingInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = this->file(InodeId(100002));
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    auto hit = co_await this->cached(inode.id);
    CO_ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, inode);
    txn->reset();
    inode.acl.perm = p700;
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    hit = co_await this->cached(inode.id);
    CO_ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->acl.perm, p700);
    txn->reset();
    CO_ASSERT_OK(co_await txn->clear(inode.packKey()));
    CO_ASSERT_OK(co_await txn->commit());
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
    this->expectFinished();
  }());
}

TYPED_TEST(TestTransactionCache, DirectoryEntryReadsAndCommittedDeletionPopulatePointCache) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto entry = DirEntry::newFile(InodeId(100010), "entry", InodeId(100011));
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await entry.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    txn->reset();
    auto before = this->directory_.reads.load();
    auto hit = co_await this->stack_.metaCache->dirEntry(*txn, entry.parent, entry.name);
    CO_ASSERT_OK(hit);
    CO_ASSERT_TRUE(hit->value.has_value());
    EXPECT_EQ(this->directory_.reads.load(), before + 1);
    const std::array<String, 1> keys{entry.packKey()};
    this->stack_.metaCache->erase(keys);
    CO_ASSERT_OK(co_await txn->get(entry.packKey()));
    before = this->directory_.reads.load();
    hit = co_await this->stack_.metaCache->dirEntry(*txn, entry.parent, entry.name);
    CO_ASSERT_OK(hit);
    CO_ASSERT_TRUE(hit->value.has_value());
    EXPECT_EQ(this->directory_.reads.load(), before + 1);
    CO_ASSERT_OK(co_await txn->clear(entry.packKey()));
    CO_ASSERT_OK(co_await txn->commit());
    txn->reset();
    before = this->directory_.reads.load();
    auto absent = co_await this->stack_.metaCache->dirEntry(*txn, entry.parent, entry.name);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value.has_value());
    EXPECT_EQ(this->directory_.reads.load(), before + 1);
  }());
}

TYPED_TEST(TestTransactionCache, OwnWritesAndDisabledAdmissionNeverPopulateSharedCache) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = this->file(InodeId(100003));
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    this->erase(inode.id);
    txn->reset();
    inode.acl.perm = p700;
    CO_ASSERT_OK(co_await inode.store(*txn));
    auto own = co_await Inode::snapshotLoad(*txn, inode.id);
    CO_ASSERT_OK(own);
    CO_ASSERT_TRUE(own->has_value());
    EXPECT_EQ((*own)->acl.perm, p700);
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
    CO_ASSERT_OK(co_await txn->cancel());
    txn->reset();
    txn->disableCacheFill();
    CO_ASSERT_OK(co_await Inode::load(*txn, inode.id));
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
    txn->reset();
    CO_ASSERT_OK(co_await Inode::load(*txn, inode.id));
    auto original = co_await this->cached(inode.id);
    CO_ASSERT_TRUE(original.has_value());
    EXPECT_EQ(original->acl.perm, Acl::root().perm);
  }());
}

// Cached values cannot serve read-your-writes: a cached read on a transaction
// that has written, or has ended, is a caller bug and terminates the process.
TYPED_TEST(TestTransactionCache, CachedReadAfterWriteOrEndIsFatal) {
  const auto previous = ::testing::FLAGS_gtest_death_test_style;
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  SCOPE_EXIT { ::testing::FLAGS_gtest_death_test_style = previous; };
  const auto inode = this->file(InodeId(100014));
  EXPECT_DEATH(folly::coro::blockingWait([&]() -> CoTask<void> {
                 auto txn = this->cacheAware_->createReadWriteTransaction();
                 CO_ASSERT_OK(co_await inode.store(*txn));
                 (void)co_await this->stack_.metaCache->inode(*txn, inode.id);
               }()),
               "has written or ended");
  EXPECT_DEATH(folly::coro::blockingWait([&]() -> CoTask<void> {
                 auto txn = this->cacheAware_->createReadWriteTransaction();
                 CO_ASSERT_OK(co_await txn->cancel());
                 (void)co_await this->stack_.metaCache->list(*txn, inode.id, "", 1);
               }()),
               "has written or ended");
}

TYPED_TEST(TestTransactionCache, LockedFallbackCannotBeReadmittedByOrdinaryReadHook) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto inode = this->file(InodeId(100004));
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    const auto bucket = meta_cache_directory::Dependency::point(Inode::packKey(inode.id)).bucket();
    this->directory_.publish(bucket, meta_cache_directory::kLocked);
    txn->reset();
    auto result = co_await this->stack_.metaCache->inode(*txn, inode.id);
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(result->value.has_value());
    EXPECT_FALSE(txn->cacheFillAllowed());
    const auto before = this->directory_.reads.load();
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
    EXPECT_EQ(this->directory_.reads.load(), before);  // no local candidate was readmitted
  }());
}

// A write in flight on one key of a bulk load only keeps that key uncached. The
// rest of the batch is admitted, and the transaction's later cached reads
// still use the cache; only its ordinary reads stop admitting.
TYPED_TEST(TestTransactionCache, RefusedKeyDoesNotSuppressOtherKeysOrLaterCachedReads) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto locked = this->file(InodeId(100006)), missed = this->file(InodeId(100007)),
               later = this->file(InodeId(100008)), ordinary = this->file(InodeId(100009));
    for (const auto *inode : {&locked, &missed, &later, &ordinary}) CO_ASSERT_OK(co_await this->write(*inode));
    this->erase(missed.id);
    this->erase(ordinary.id);
    const auto bucket = this->bucketOf(locked.id);
    for (const auto *inode : {&missed, &later, &ordinary}) CO_ASSERT_NE(this->bucketOf(inode->id), bucket);
    const auto previous = this->directory_.word(bucket);
    this->directory_.publish(bucket, meta_cache_directory::kLocked);

    auto txn = this->cacheAware_->createReadonlyTransaction();
    const std::array ids{locked.id, missed.id};
    for (auto &loaded : co_await this->stack_.metaCache->inodes(*txn, ids, 8)) CO_ASSERT_OK(loaded);
    this->directory_.publish(bucket, previous);
    EXPECT_TRUE(txn->cacheUsable());
    EXPECT_FALSE(txn->cacheFillAllowed());
    EXPECT_FALSE((co_await this->cached(locked.id)).has_value());
    EXPECT_TRUE((co_await this->cached(missed.id)).has_value());

    // A valid entry is still served to this transaction, after one validation.
    const auto reads = this->directory_.reads.load();
    CollectedSamples drained;
    CO_ASSERT_OK(co_await this->stack_.metaCache->inode(*txn, later.id, kGetattr));
    CollectedSamples samples;
    EXPECT_EQ(this->directory_.reads.load(), reads + 1);
    EXPECT_EQ(samples.sum("meta_cache.inode_access", "hit"), 1);
    EXPECT_EQ(samples.sum("meta_cache.inode_access"), 1);

    // The refused key could be read again by a fallback path of the same
    // transaction, so none of its ordinary reads are admitted any more.
    CO_ASSERT_OK(co_await Inode::snapshotLoad(*txn, ordinary.id));
    EXPECT_FALSE((co_await this->cached(ordinary.id)).has_value());
  }());
}

// A miss of a cached read is loaded and admitted by that read alone: the
// transaction's own read hook stays out of it.
TYPED_TEST(TestTransactionCache, CachedReadMissIsLoadedAndAdmittedOnce) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto inode = this->file(InodeId(100012));
    CO_ASSERT_OK(co_await this->write(inode));
    this->erase(inode.id);
    // Freeze control refreshes: the backend counters below must only see this read.
    co_await this->stack_.view->stop();
    CO_ASSERT_OK(co_await this->stack_.view->refresh());
    auto txn = this->cacheAware_->createReadonlyTransaction();
    CollectedSamples drained;
    CO_ASSERT_OK(co_await this->stack_.metaCache->inode(*txn, inode.id, kGetattr));
    CollectedSamples samples;
    EXPECT_EQ(samples.sum("meta_cache.inode_access", "absent"), 1);
    EXPECT_EQ(samples.sum("meta_cache.inode_access"), 1);
    if constexpr (std::is_same_v<TypeParam, kv::fdb::DB>) {
      EXPECT_EQ(samples.sum("fdb_total_count_snapshot_get"), 1);
      EXPECT_EQ(samples.sum("fdb_total_count_get_read_version"), 1);
    }
    EXPECT_TRUE(txn->cacheFillAllowed());
    EXPECT_TRUE((co_await this->cached(inode.id)).has_value());
  }());
}

TYPED_TEST(TestTransactionCache, ReadAndCommitFillsSwitchOffIndependently) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto inode = this->file(InodeId(100013));
    auto &cache = *this->stack_.metaCache;
    SCOPE_EXIT { cache.setFillOptions(true, true); };

    // Without commit fills a write only drops the local copy.
    cache.setFillOptions(true, false);
    CO_ASSERT_OK(co_await this->write(inode));
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
    auto reader = this->cacheAware_->createReadonlyTransaction();
    CO_ASSERT_OK(co_await Inode::snapshotLoad(*reader, inode.id));
    EXPECT_TRUE((co_await this->cached(inode.id)).has_value());

    // Without read fills only the commit and cached reads admit.
    cache.setFillOptions(false, true);
    inode.acl.perm = p700;
    CO_ASSERT_OK(co_await this->write(inode));
    auto hit = co_await this->cached(inode.id);
    CO_ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->acl.perm, p700);
    this->erase(inode.id);
    reader = this->cacheAware_->createReadonlyTransaction();
    CO_ASSERT_OK(co_await Inode::snapshotLoad(*reader, inode.id));
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
    CO_ASSERT_OK(co_await cache.inode(*reader, inode.id));
    EXPECT_TRUE((co_await this->cached(inode.id)).has_value());

    // A value admitted before its switch went off is not stored after it.
    const auto key = Inode::packKey(inode.id);
    const auto version = co_await reader->getReadVersion();
    CO_ASSERT_OK(version);
    for (const auto source : {MetaCache::FillSource::Read, MetaCache::FillSource::Commit}) {
      const bool read = source == MetaCache::FillSource::Read;
      this->erase(inode.id);
      cache.setFillOptions(true, true);
      EXPECT_TRUE(cache.fills(source, key));
      cache.setFillOptions(!read, read);
      cache.fill(source, key, serde::serialize(inode.data()), *version);
      EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
      cache.setFillOptions(true, true);
      cache.fill(source, key, serde::serialize(inode.data()), *version);
      EXPECT_TRUE((co_await this->cached(inode.id)).has_value());
    }
  }());
}

TYPED_TEST(TestTransactionCache, PredicateRejectsWithoutValidationAndDisableStopsAdmission) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto inode = this->file(InodeId(100005));
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    const auto before = this->directory_.reads.load();
    size_t predicates = 0;
    auto probe = this->cacheAware_->createReadonlyTransaction();
    auto rejected = co_await this->stack_.metaCache->tryInode([&]() -> IReadOnlyTransaction & { return *probe; },
                                                              inode.id,
                                                              [&](const Inode &) -> CoTask<bool> {
                                                                ++predicates;
                                                                co_return false;
                                                              });
    EXPECT_FALSE(rejected.inode.has_value());
    EXPECT_EQ(predicates, 1);
    EXPECT_EQ(this->directory_.reads.load(), before);
    this->stack_.metaCache->setReadEnabled(false);
    this->erase(inode.id);
    txn->reset();
    CO_ASSERT_OK(co_await Inode::load(*txn, inode.id));
    CO_ASSERT_OK(co_await inode.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    EXPECT_EQ(this->stack_.metaCache->bytes(), 0);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
