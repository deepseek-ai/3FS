#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <utility>

#include "common/kv/mem/MemKVEngine.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta/ListTestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {
namespace {

using meta_cache_directory::Dependency;
using meta_cache_directory::client::ControlView;
using meta_cache_directory::client::Validator;

struct RefreshReads {
  size_t transactions = 0;
  size_t versions = 0;
  size_t points = 0;
  size_t ranges = 0;
  bool versionError = false;
  std::optional<int64_t> versionOverride;
  std::function<CoTask<void>()> afterVersion, afterPoint, afterRange;
};

class RefreshReadTransaction final : public IReadOnlyTransaction {
 public:
  RefreshReadTransaction(std::unique_ptr<IReadOnlyTransaction> base, RefreshReads &reads)
      : base_(std::move(base)),
        reads_(reads) {}

  void setReadVersion(int64_t version) override { base_->setReadVersion(version); }
  CoTryTask<int64_t> getReadVersion() override {
    ++reads_.versions;
    if (reads_.versionError) co_return makeError(TransactionCode::kRetryable, "injected refresh GRV failure");
    auto result = co_await base_->getReadVersion();
    if (reads_.versionOverride) result = *reads_.versionOverride;
    if (reads_.afterVersion) {
      auto hook = std::exchange(reads_.afterVersion, {});
      co_await hook();
    }
    co_return result;
  }
  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    ++reads_.points;
    auto result = co_await base_->snapshotGet(key);
    if (reads_.afterPoint) {
      auto hook = std::exchange(reads_.afterPoint, {});
      co_await hook();
    }
    co_return result;
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    ++reads_.ranges;
    auto result = co_await base_->snapshotGetRange(begin, end, limit);
    if (reads_.afterRange) {
      auto hook = std::exchange(reads_.afterRange, {});
      co_await hook();
    }
    co_return result;
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    co_return co_await snapshotGetRange(begin, end, limit);
  }
  CoTryTask<void> cancel() override { co_return co_await base_->cancel(); }
  void reset() override { base_->reset(); }

 private:
  std::unique_ptr<IReadOnlyTransaction> base_;
  RefreshReads &reads_;
};

class RefreshReadEngine final : public kv::IKVEngine {
 public:
  explicit RefreshReadEngine(kv::IKVEngine &base)
      : base_(base) {}
  std::unique_ptr<IReadOnlyTransaction> createReadonlyTransaction() override {
    ++reads.transactions;
    return std::make_unique<RefreshReadTransaction>(base_.createReadonlyTransaction(), reads);
  }
  std::unique_ptr<IReadWriteTransaction> createReadWriteTransaction() override {
    return base_.createReadWriteTransaction();
  }
  RefreshReads reads;

 private:
  kv::IKVEngine &base_;
};

class TestMetaCacheRefresh : public ::testing::Test {
 protected:
  void SetUp() override {
    auto startup = meta_cache_directory::ControlStore::forTesting(engine);
    ASSERT_OK(folly::coro::blockingWait(meta_cache_directory::activate(startup, directory.descriptor)));
    ASSERT_OK(folly::coro::blockingWait(view.refresh()));
    cache = std::make_unique<MetaCache>(validator, TestCacheConfig(), &control);
    cache->setAuditOptions(0.0, 64);
  }
  static InodeId inodeId(uint64_t first = 1) {
    for (uint64_t id = first;; ++id)
      if (meta_cache_directory::Layout::shardFor(Dependency::point(Inode::packKey(InodeId(id))).bucket()) == 0)
        return InodeId(id);
  }
  static InodeId listParent(uint64_t first = 1) {
    for (uint64_t id = first;; ++id)
      if (meta_cache_directory::Layout::shardFor(MetaKeyPolicy::listing(InodeId(id)).bucket()) == 0) return InodeId(id);
  }
  static String entryName(InodeId parent, size_t first = 0) {
    for (size_t index = first;; ++index) {
      auto name = "entry-" + std::to_string(index);
      if (meta_cache_directory::Layout::shardFor(Dependency::point(DirEntry::packKey(parent, name)).bucket()) == 0)
        return name;
    }
  }
  // Fault injection below the guarded transaction API deliberately leaves the
  // directory unchanged, so only the refresh watermark can invalidate a hit.
  void write(const String &key, String value) {
    ASSERT_OK(engine.getKV().commit(engine.getKV().version(), {}, {}, {{key, std::move(value)}}, {}));
  }
  void writeInode(InodeId id, uint32_t nlink = 1) {
    auto inode =
        Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now());
    inode.nlink = nlink;
    write(inode.packKey(), serde::serialize(inode.data()));
  }
  void writeEntry(InodeId parent, const String &name, InodeId id = InodeId(1234)) {
    const auto entry = DirEntry::newFile(parent, name, id);
    write(entry.packKey(), serde::serialize(entry.data()));
  }
  void requestRefresh() {
    cache->setReadEnabled(false);
    cache->setReadEnabled(true);
  }

  kv::MemKVEngine engine;
  RefreshReadEngine control{engine};
  meta_cache_directory::ControlStore store{meta_cache_directory::ControlStore::forTesting(engine, 5_s, 10_s)};
  meta_cache_directory::test::MemoryDirectory directory;
  ControlView view{store};
  Validator validator{directory, view};
  std::unique_ptr<MetaCache> cache;
};

TEST_F(TestMetaCacheRefresh, InvalidatesPointNegativeRangeAndEofWithoutClearingLru) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    const auto parent = listParent();
    const auto emptyParent = listParent(parent.u64() + 1);
    const auto name = entryName(parent);
    const auto missing = entryName(parent, std::stoull(name.substr(6)) + 1);
    writeInode(id);
    writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    CO_ASSERT_OK(co_await cache->dirEntry(*fill, parent, name));
    auto absent = co_await cache->dirEntry(*fill, parent, missing);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value);
    CO_ASSERT_OK(co_await cache->list(*fill, parent, "", 3));
    CO_ASSERT_OK(co_await cache->list(*fill, emptyParent, "", 3));
    const auto bytes = cache->bytes();
    const auto listBytes = cache->listBytes();
    EXPECT_GT(bytes, 0);
    EXPECT_GT(listBytes, 0);

    writeInode(id, 2);
    writeEntry(parent, name, InodeId(99));
    writeEntry(parent, missing);
    writeEntry(emptyParent, "new");
    cache->setReadEnabled(false);
    EXPECT_FALSE(cache->readReady());
    EXPECT_EQ(cache->bytes(), bytes);
    EXPECT_EQ(cache->listBytes(), listBytes);
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    EXPECT_EQ(control.reads.transactions, 0);
    auto disabled = engine.createReadonlyTransaction();
    auto value = co_await cache->inode(*disabled, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
    EXPECT_EQ(cache->bytes(), bytes);  // No admission while disabled.

    cache->setReadEnabled(true);
    EXPECT_FALSE(cache->readReady());
    auto pending = engine.createReadonlyTransaction();
    auto listing = co_await cache->list(*pending, emptyParent, "", 3);
    CO_ASSERT_OK(listing);
    EXPECT_EQ(test::namesOf(*listing), (std::vector<String>{"new"}));
    EXPECT_EQ(cache->listBytes(), listBytes);
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    EXPECT_TRUE(cache->readReady());
    EXPECT_EQ(control.reads.transactions, 1);
    EXPECT_EQ(control.reads.versions, 1);
    EXPECT_EQ(cache->bytes(), bytes);
    EXPECT_EQ(cache->listBytes(), listBytes);

    RefreshReads calls;
    RefreshReadTransaction fresh(engine.createReadonlyTransaction(), calls);
    value = co_await cache->inode(fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
    auto entry = co_await cache->dirEntry(fresh, parent, name);
    CO_ASSERT_OK(entry);
    CO_ASSERT_TRUE(entry->value);
    EXPECT_EQ(entry->value->id, InodeId(99));
    entry = co_await cache->dirEntry(fresh, parent, missing);
    CO_ASSERT_OK(entry);
    EXPECT_TRUE(entry->value);
    listing = co_await cache->list(fresh, parent, "", 3);
    CO_ASSERT_OK(listing);
    EXPECT_EQ(listing->entries.size(), 2);
    listing = co_await cache->list(fresh, emptyParent, "", 3);
    CO_ASSERT_OK(listing);
    EXPECT_EQ(test::namesOf(*listing), (std::vector<String>{"new"}));
    EXPECT_FALSE(listing->more);
    EXPECT_EQ(calls.points, 3);
    EXPECT_EQ(calls.ranges, 2);
    CO_ASSERT_OK(co_await fresh.cancel());
    CO_ASSERT_OK(co_await cache->inode(fresh, id));
    CO_ASSERT_OK(co_await cache->dirEntry(fresh, parent, name));
    CO_ASSERT_OK(co_await cache->dirEntry(fresh, parent, missing));
    CO_ASSERT_OK(co_await cache->list(fresh, parent, "", 3));
    CO_ASSERT_OK(co_await cache->list(fresh, emptyParent, "", 3));
    EXPECT_EQ(calls.points, 3);
    EXPECT_EQ(calls.ranges, 2);
  }());
}

TEST_F(TestMetaCacheRefresh, MultiBlockListingRefreshWarmsEveryBlockInOneRead) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    const std::vector<String> names{"a", "b", "c", "d", "e", "f", "g", "h", "i"};
    for (const auto &name : names) writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    auto page = co_await cache->list(*fill, parent, "", 9);
    CO_ASSERT_OK(page);
    EXPECT_EQ(test::namesOf(*page), names);
    EXPECT_FALSE(page->more);

    // Advance GRV without changing this directory's stamp or contents. The
    // page spans three blocks; replacing only the first expired block leaves
    // the other old covering blocks incorrectly suppressing fresh admission.
    writeInode(inodeId());
    requestRefresh();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    RefreshReads calls;
    RefreshReadTransaction fresh(engine.createReadonlyTransaction(), calls);
    page = co_await cache->list(fresh, parent, "", 9);
    CO_ASSERT_OK(page);
    EXPECT_EQ(test::namesOf(*page), names);
    EXPECT_FALSE(page->more);
    EXPECT_EQ(calls.ranges, 1);

    // One complete refill must warm every block, including the final EOF.
    CO_ASSERT_OK(co_await fresh.cancel());
    page = co_await cache->list(fresh, parent, "", 9);
    CO_ASSERT_OK(page);
    EXPECT_EQ(test::namesOf(*page), names);
    EXPECT_FALSE(page->more);
    EXPECT_EQ(calls.ranges, 1);
  }());
}

TEST_F(TestMetaCacheRefresh, EqualVersionRemainsUsableAndRepeatedEnableIsIdempotent) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    const auto parent = listParent();
    writeInode(id);
    writeEntry(parent, "a");
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    CO_ASSERT_OK(co_await cache->list(*fill, parent, "", 3));
    CO_ASSERT_OK(co_await fill->cancel());
    requestRefresh();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    // No intervening commit: cached snapshot == minimum valid version.
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    CO_ASSERT_OK(co_await cache->list(*fill, parent, "", 3));
    cache->setReadEnabled(true);
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    EXPECT_TRUE(cache->readReady());
    EXPECT_EQ(control.reads.transactions, 1);
  }());
}

TEST_F(TestMetaCacheRefresh, FailedAndInvalidVersionsKeepReadsAndAdmissionDisabled) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    writeInode(id, 2);
    requestRefresh();
    control.reads.versionError = true;
    EXPECT_FALSE(co_await cache->refreshReadVersion());
    EXPECT_FALSE(cache->readReady());
    control.reads.versionError = false;
    control.reads.versionOverride = -1;
    EXPECT_FALSE(co_await cache->refreshReadVersion());
    EXPECT_FALSE(cache->readReady());
    auto fresh = engine.createReadonlyTransaction();
    auto value = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
    CO_ASSERT_OK(co_await fresh->cancel());
    EXPECT_FALSE(co_await cache->inode(*fresh, id));
    control.reads.versionOverride.reset();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    EXPECT_TRUE(cache->readReady());
    fresh = engine.createReadonlyTransaction();
    value = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
  }());
}

TEST_F(TestMetaCacheRefresh, DelayedRefreshCannotEnableALaterToggle) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    requestRefresh();
    folly::coro::Baton entered, release;
    control.reads.afterVersion = [&]() -> CoTask<void> {
      entered.post();
      co_await release;
    };
    auto refresh = [&]() -> CoTask<void> { CO_ASSERT_OK(co_await cache->refreshReadVersion()); };
    auto toggle = [&]() -> CoTask<void> {
      co_await entered;
      writeInode(id, 2);
      requestRefresh();
      release.post();
    };
    co_await folly::coro::collectAll(refresh(), toggle());
    EXPECT_FALSE(cache->readReady());
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    EXPECT_TRUE(cache->readReady());
    EXPECT_EQ(control.reads.transactions, 2);
  }());
}

TEST_F(TestMetaCacheRefresh, RefreshWatermarkNeverMovesBackwards) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    const auto oldVersion = engine.getKV().version();
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    writeInode(id, 2);
    requestRefresh();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    requestRefresh();
    control.reads.versionOverride = oldVersion;
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    control.reads.versionOverride.reset();
    auto fresh = engine.createReadonlyTransaction();
    auto value = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
  }());
}

TEST_F(TestMetaCacheRefresh, OldPointFillIsNotServedAfterRefresh) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    folly::coro::Baton entered, release;
    RefreshReads calls;
    calls.afterPoint = [&]() -> CoTask<void> {
      entered.post();
      co_await release;
    };
    RefreshReadTransaction old(engine.createReadonlyTransaction(), calls);
    auto delayed = [&]() -> CoTask<void> {
      auto value = co_await cache->inode(old, id);
      CO_ASSERT_OK(value);
      CO_ASSERT_TRUE(value->value);
      EXPECT_EQ(value->value->nlink, 1);  // This caller still owns its old KV snapshot.
    };
    auto refresh = [&]() -> CoTask<void> {
      co_await entered;
      writeInode(id, 2);
      requestRefresh();
      auto result = co_await cache->refreshReadVersion();
      release.post();
      CO_ASSERT_OK(result);
    };
    co_await folly::coro::collectAll(delayed(), refresh());
    auto fresh = engine.createReadonlyTransaction();
    auto value = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
  }());
}

TEST_F(TestMetaCacheRefresh, OldRangeFillCannotReplaceNewRangeWithTheSameDirectoryStamp) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    writeEntry(parent, "a");
    folly::coro::Baton entered, release;
    RefreshReads calls;
    calls.afterRange = [&]() -> CoTask<void> {
      entered.post();
      co_await release;
    };
    RefreshReadTransaction old(engine.createReadonlyTransaction(), calls);
    auto delayed = [&]() -> CoTask<void> {
      auto page = co_await cache->list(old, parent, "", 3);
      CO_ASSERT_OK(page);
      EXPECT_EQ(test::namesOf(*page), (std::vector<String>{"a"}));
    };
    auto refresh = [&]() -> CoTask<void> {
      co_await entered;
      writeEntry(parent, "b");
      requestRefresh();
      auto refreshed = co_await cache->refreshReadVersion();
      auto fresh = engine.createReadonlyTransaction();
      auto page = co_await cache->list(*fresh, parent, "", 3);
      release.post();
      CO_ASSERT_OK(refreshed);
      CO_ASSERT_OK(page);
      EXPECT_EQ(test::namesOf(*page), (std::vector<String>{"a", "b"}));
    };
    co_await folly::coro::collectAll(delayed(), refresh());
    auto hitOnly = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await hitOnly->cancel());
    auto page = co_await cache->list(*hitOnly, parent, "", 3);
    CO_ASSERT_OK(page);
    EXPECT_EQ(test::namesOf(*page), (std::vector<String>{"a", "b"}));
  }());
}

TEST_F(TestMetaCacheRefresh, RefreshDoesNotResetAuditFuse) {
  MetaCache::ExpectAuditMismatch expectMismatch;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    writeInode(id, 2);
    cache->setAuditOptions(1.0, 64);
    auto fresh = engine.createReadonlyTransaction();
    CO_AWAIT_ASSERT_ERROR(TransactionCode::kRetryable, cache->inode(*fresh, id));
    EXPECT_TRUE(cache->auditFused());
    requestRefresh();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    EXPECT_TRUE(cache->auditFused());
    writeInode(id, 3);
    fresh = engine.createReadonlyTransaction();
    auto value = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 3);
  }());
}

TEST_F(TestMetaCacheRefresh, BenchmarkModeStillHonorsRefreshVersionsForPointsAndRanges) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    TestCacheConfig config(1 << 20, 4, 3);
    config.set_unsafe_skip_validation_for_benchmark(true);
    cache = std::make_unique<MetaCache>(validator, config, &control);
    const auto id = inodeId();
    const auto parent = listParent();
    writeInode(id);
    writeEntry(parent, "a");
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_OK(co_await cache->inode(*fill, id));
    CO_ASSERT_OK(co_await cache->list(*fill, parent, "", 3));
    // Even benchmark ranges need their actual snapshot for the equality case.
    requestRefresh();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    CO_ASSERT_OK(co_await fill->cancel());
    CO_ASSERT_OK(co_await cache->list(*fill, parent, "", 3));
    writeInode(id, 2);
    writeEntry(parent, "b");
    requestRefresh();
    CO_ASSERT_OK(co_await cache->refreshReadVersion());
    auto fresh = engine.createReadonlyTransaction();
    auto value = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->value);
    EXPECT_EQ(value->value->nlink, 2);
    auto page = co_await cache->list(*fresh, parent, "", 3);
    CO_ASSERT_OK(page);
    EXPECT_EQ(test::namesOf(*page), (std::vector<String>{"a", "b"}));
    EXPECT_EQ(directory.reads, 0);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
