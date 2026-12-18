#include <algorithm>
#include <atomic>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <gtest/gtest.h>
#include <initializer_list>
#include <optional>
#include <random>
#include <utility>
#include <vector>

#include "fdb/FDBKVEngine.h"
#include "fdb/FDBTransaction.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta/ListTestHelpers.h"
#include "tests/meta/UntrackedTestTransaction.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {
namespace {

using meta_cache_directory::Dependency;
using meta_cache_directory::client::ControlView;
using meta_cache_directory::client::Validator;

constexpr size_t kListPageSize = TestCacheConfig::kListPageSize;

class TestMetaCache : public meta_cache_directory::CacheFDBTestBase {
 protected:
  void SetUp() override {
    meta_cache_directory::CacheFDBTestBase::SetUp();
    if (HasFatalFailure() || IsSkipped()) return;
    store = std::make_unique<meta_cache_directory::ControlStore>(
        meta_cache_directory::ControlStore::forTesting(db_, 5_s, 10_s));
    auto active = folly::coro::blockingWait(meta_cache_directory::activate(*store, directory.descriptor));
    if (!active) FAIL() << active.error().describe();
    floor = active->floorVersion;
    view = std::make_unique<ControlView>(*store);
    auto refreshed = folly::coro::blockingWait(view->refresh());
    if (!refreshed) FAIL() << refreshed.error().describe();
  }

  // Only shard 0 has a control record, so every cached key must map there.
  static uint32_t shardOf(std::string_view key) {
    return meta_cache_directory::Layout::shardFor(Dependency::point(key).bucket());
  }
  // The FDB contents survive a test, so every test picks its own id range.
  static std::vector<InodeId> inodeIds(size_t count) {
    std::vector<InodeId> ids;
    for (uint64_t id = 1 + folly::Random::rand64() % 1000000000ull; ids.size() < count; ++id)
      if (shardOf(Inode::packKey(InodeId(id))) == 0) ids.push_back(InodeId(id));
    return ids;
  }
  static String dirEntryName(InodeId parent) {
    for (size_t i = 0;; ++i) {
      auto name = "name-" + Uuid::random().toHexString() + "-" + std::to_string(i);
      if (shardOf(DirEntry::packKey(parent, name)) == 0) return name;
    }
  }
  // A fresh directory whose listing dependency maps to shard 0.
  static InodeId listParent() {
    for (uint64_t id = 1 + folly::Random::rand64() % 1000000000ull;; ++id)
      if (meta_cache_directory::Layout::shardFor(MetaKeyPolicy::listing(InodeId(id)).bucket()) == 0) return InodeId(id);
  }

  // Writes a key straight into FDB, as a committed business write would.
  void write(const String &key, const String &value) {
    tests::UntrackedTestTransaction<kv::FDBTransaction> txn{kv::fdb::Transaction(db_)};
    auto stored = folly::coro::blockingWait([&]() -> CoTryTask<void> { co_return co_await txn.set(key, value); }());
    if (!stored) FAIL() << stored.error().describe();
    auto committed = folly::coro::blockingWait(txn.commit());
    if (!committed) FAIL() << committed.error().describe();
    version = txn.getCommittedVersion();
  }
  void writeInode(const Inode &inode) { write(Inode::packKey(inode.id), serde::serialize(inode.data())); }
  void writeEntry(const DirEntry &entry) { write(entry.packKey(), serde::serialize(entry.data())); }
  void writeEntries(InodeId parent, const std::vector<String> &names) {
    tests::UntrackedTestTransaction<kv::FDBTransaction> txn{kv::fdb::Transaction(db_)};
    auto committed = folly::coro::blockingWait([&]() -> CoTryTask<void> {
      for (size_t index = 0; index < names.size(); ++index) {
        const auto entry = DirEntry::newFile(parent, names[index], InodeId(1000 + index));
        CO_RETURN_ON_ERROR(co_await txn.set(entry.packKey(), serde::serialize(entry.data())));
      }
      co_return co_await txn.commit();
    }());
    if (!committed) FAIL() << committed.error().describe();
    version = txn.getCommittedVersion();
  }

  // Shard 0 of an in-process directory; the test publishes its words directly.
  meta_cache_directory::test::MemoryDirectory directory;
  std::unique_ptr<meta_cache_directory::ControlStore> store;
  std::unique_ptr<ControlView> view;
  uint64_t floor = 0;
  int64_t version = 0;
};

TEST_F(TestMetaCache, InodeHitsAreValidatedAndMissesAreCached) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    auto ids = inodeIds(2);
    const auto id = ids[0];
    writeInode(Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now()));
    kv::FDBTransaction txn{kv::fdb::Transaction(db_)};

    // First read: FDB, then cached at the transaction's read version.
    auto first = co_await cache.inode(txn, id);
    CO_ASSERT_OK(first);
    CO_ASSERT_TRUE(first->value);
    EXPECT_EQ(first->value->id, id);
    EXPECT_FALSE(first->hit);
    EXPECT_EQ(directory.reads, 0);
    EXPECT_GT(cache.bytes(), 0);

    // Second read: cache hit, validated by one directory read and no FDB read.
    auto second = co_await cache.inode(txn, id);
    CO_ASSERT_OK(second);
    CO_ASSERT_TRUE(second->value);
    EXPECT_TRUE(second->hit);
    EXPECT_EQ(second->version, first->version);
    EXPECT_EQ(directory.reads, 1);

    // The writer publishes a newer version: the copy is stale and reloaded.
    directory.publish(Dependency::point(Inode::packKey(id)).bucket(), uint64_t(version) + 1);
    kv::FDBTransaction after{kv::fdb::Transaction(db_)};
    auto third = co_await cache.inode(after, id);
    CO_ASSERT_OK(third);
    CO_ASSERT_TRUE(third->value);
    EXPECT_FALSE(third->hit);
    EXPECT_EQ(directory.reads, 2);

    auto absent = co_await cache.inode(txn, ids[1]);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value);
  }());
}

TEST_F(TestMetaCache, LockedAndUnreadableShardsAreNeverServedOrReadmitted) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto id = inodeIds(1)[0];
    writeInode(Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now()));
    const auto key = Inode::packKey(id);
    const auto bucket = Dependency::point(key).bucket();
    kv::FDBTransaction txn{kv::fdb::Transaction(db_)};

    // A write in flight: the copy must not be served, and the value reloaded
    // while the write is pending must not be re-admitted (Validator's Locked
    // contract), so the call after it is a plain miss.
    directory.publish(bucket, meta_cache_directory::kLocked);
    CO_ASSERT_TRUE(co_await cache.inode(txn, id));  // miss: loaded and cached
    EXPECT_GT(cache.bytes(), 0);
    auto locked = co_await cache.inode(txn, id);  // Locked: dropped and reloaded uncached
    CO_ASSERT_OK(locked);
    EXPECT_FALSE(locked->hit);
    EXPECT_EQ(cache.bytes(), 0);

    // No RDMA answers: the same, and the copy is dropped rather than trusted.
    directory.unavailable = true;
    CO_ASSERT_TRUE(co_await cache.inode(txn, id));  // miss: loaded, admitted again
    EXPECT_GT(cache.bytes(), 0);
    auto unavailable = co_await cache.inode(txn, id);  // Unavailable: dropped and reloaded uncached
    CO_ASSERT_OK(unavailable);
    EXPECT_FALSE(unavailable->hit);
    EXPECT_EQ(cache.bytes(), 0);
  }());
}

TEST_F(TestMetaCache, DirEntryCachesAbsenceAndReloadsAfterAChange) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = InodeId(7);
    const auto name = dirEntryName(parent);
    const auto child = inodeIds(1)[0];
    const auto key = DirEntry::packKey(parent, name);

    kv::FDBTransaction txn{kv::fdb::Transaction(db_)};
    // Absence is cached, and a later call answers from it without FDB.
    auto absent = co_await cache.dirEntry(txn, parent, name);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value);
    EXPECT_GT(cache.bytes(), 0);
    auto cached = co_await cache.dirEntry(txn, parent, name);
    CO_ASSERT_OK(cached);
    EXPECT_FALSE(cached->value);
    EXPECT_EQ(directory.reads, 1);

    // Creating the name publishes a version; the cached absence is dropped.
    directory.publish(Dependency::point(key).bucket(), uint64_t(version) + 1);
    DirEntry entry = DirEntry::newFile(parent, name, child);
    tests::UntrackedTestTransaction<kv::FDBTransaction> write{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await write.set(key, serde::serialize(entry.data())));
    CO_ASSERT_OK(co_await write.commit());
    directory.publish(Dependency::point(key).bucket(), uint64_t(write.getCommittedVersion()));
    kv::FDBTransaction after{kv::fdb::Transaction(db_)};
    auto loaded = co_await cache.dirEntry(after, parent, name);
    CO_ASSERT_OK(loaded);
    CO_ASSERT_TRUE(loaded->value);
    EXPECT_EQ(loaded->value->id, child);
  }());
}

TEST_F(TestMetaCache, BulkLoadValidatesInOneBatchAndFillsMisses) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto ids = inodeIds(10);
    for (auto id : ids)
      writeInode(
          Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now()));
    kv::FDBTransaction txn{kv::fdb::Transaction(db_)};
    auto all = co_await cache.inodes(txn, ids, 4);
    EXPECT_EQ(all.size(), ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
      CO_ASSERT_OK(all[i]);
      CO_ASSERT_TRUE(all[i]->value);
      EXPECT_EQ(all[i]->value->id, ids[i]);
    }
    EXPECT_EQ(directory.reads, 0);

    auto again = co_await cache.inodes(txn, ids, 4);
    for (size_t i = 0; i < ids.size(); ++i) CO_ASSERT_TRUE(again[i]->value);
    EXPECT_EQ(directory.reads, 1);  // one batch for every shard

    // One inode changing only invalidates its own entry.
    const auto bucket = Dependency::point(Inode::packKey(ids[3])).bucket();
    directory.publish(bucket, uint64_t(version) + 1);
    auto mixed = co_await cache.inodes(txn, ids, 4);
    for (size_t i = 0; i < ids.size(); ++i) CO_ASSERT_TRUE(mixed[i]->value);
  }());
}

// The production write path: a transaction from the cache-aware engine commits
// an inode, invalidates the old copy, then fills the final mutation at its commit version.
TEST_F(TestMetaCache, CommittedWritesRefreshTheLocalCopy) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    meta_cache_directory::client::Writer writer(directory, *view);
    auto base = std::make_shared<kv::FDBKVEngine>(kv::fdb::DB(std::getenv("FDB_UNITTEST_CLUSTER"), false));
    CacheAwareKVEngine engine(base, writer, cache);

    const auto id = inodeIds(1)[0];
    writeInode(Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now()));
    {
      auto txn = engine.createReadonlyTransaction();
      CO_ASSERT_TRUE(co_await cache.inode(*txn, id));
      EXPECT_GT(cache.bytes(), 0);
    }

    // The engine's transactions are tracked: the write registers with the
    // directory and the changed point is refreshed after commit.
    auto txn = engine.createReadWriteTransaction();
    CO_ASSERT_TRUE(txn);
    auto inode =
        Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now());
    inode.nlink = 2;
    CO_ASSERT_OK(co_await txn->set(Inode::packKey(id), serde::serialize(inode.data())));
    CO_ASSERT_OK(co_await txn->commit());
    EXPECT_GT(cache.bytes(), 0);

    // The next read validates the refreshed copy and sees the new value.
    const auto reads = directory.reads.load();
    auto after = engine.createReadonlyTransaction();
    auto reloaded = co_await cache.inode(*after, id);
    CO_ASSERT_OK(reloaded);
    CO_ASSERT_TRUE(reloaded->value);
    EXPECT_EQ(reloaded->value->nlink, 2);
    EXPECT_EQ(directory.reads, reads + 1);
    co_await writer.stop();
  }());
}

// Count only business-transaction I/O: ControlView refreshes use their own
// transactions and must not obscure whether a cache hit touches FDB.
class CountingReadTransaction final : public IReadOnlyTransaction {
 public:
  struct RangeRead {
    String begin;
    String end;
    bool beginInclusive;
    bool endInclusive;
    int32_t limit;
    size_t returnedCount = 0;
    bool hasMore = false;
  };

  explicit CountingReadTransaction(IReadOnlyTransaction &base)
      : base_(base) {}

  void setReadVersion(int64_t version) override { base_.setReadVersion(version); }
  CoTryTask<int64_t> getReadVersion() override {
    ++readVersions;
    if (beforeReadVersion) beforeReadVersion();
    if (readVersionError) co_return makeError(*readVersionError);
    co_return co_await base_.getReadVersion();
  }
  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    ++snapshotReads;
    auto result = co_await base_.snapshotGet(key);
    ++completedSnapshotReads;
    co_return std::move(result);
  }
  CoTryTask<std::optional<String>> get(std::string_view key) override { co_return co_await base_.get(key); }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    const auto index = snapshotRanges.size();
    snapshotRanges.push_back({String(begin.key), String(end.key), begin.inclusive, end.inclusive, limit});
    if (beforeRange) beforeRange();
    const auto backendLimit = maxRowsPerRead ? std::min(limit, *maxRowsPerRead) : limit;
    auto result = co_await base_.snapshotGetRange(begin, end, backendLimit);
    ++completedSnapshotRanges;
    if (result) {
      snapshotRanges[index].returnedCount = result->kvs.size();
      snapshotRanges[index].hasMore = result->hasMore;
    }
    co_return std::move(result);
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    ++normalRanges;
    co_return co_await base_.getRange(begin, end, limit);
  }
  CoTryTask<void> cancel() override { co_return co_await base_.cancel(); }
  void reset() override { base_.reset(); }

  size_t readVersions = 0;
  size_t snapshotReads = 0;
  size_t completedSnapshotReads = 0;
  size_t completedSnapshotRanges = 0;
  size_t normalRanges = 0;
  std::optional<int32_t> maxRowsPerRead;
  std::optional<Status> readVersionError;
  std::function<void()> beforeReadVersion;
  std::function<void()> beforeRange;
  std::vector<RangeRead> snapshotRanges;

 private:
  IReadOnlyTransaction &base_;
};

TEST_F(TestMetaCache, PointReadsCompleteFirstBatchBeforeReadingVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    const auto ids = inodeIds(3);
    for (auto id : ids)
      writeInode(
          Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now()));

    for (size_t width : {1, 2}) {
      MetaCache cache(validator, TestCacheConfig());
      kv::FDBTransaction base{kv::fdb::Transaction(db_)};
      CountingReadTransaction txn(base);
      txn.beforeReadVersion = [&] {
        EXPECT_EQ(txn.snapshotReads, width);
        EXPECT_EQ(txn.completedSnapshotReads, width);
        EXPECT_EQ(cache.bytes(), 0);
      };
      auto loaded = co_await cache.inodes(txn, ids, width);
      CO_ASSERT_EQ(loaded.size(), ids.size());
      for (size_t index = 0; index < ids.size(); ++index) {
        CO_ASSERT_OK(loaded[index]);
        CO_ASSERT_TRUE(loaded[index]->value);
        EXPECT_EQ(loaded[index]->value->id, ids[index]);
      }
      EXPECT_EQ(txn.readVersions, 1);
      EXPECT_EQ(txn.snapshotReads, ids.size());
      EXPECT_EQ(txn.completedSnapshotReads, ids.size());

      // Cached values must not require either a data read or a read version,
      // even on a fresh transaction that cannot perform successful FDB reads.
      kv::FDBTransaction cancelledBase{kv::fdb::Transaction(db_)};
      CO_ASSERT_OK(co_await cancelledBase.cancel());
      CountingReadTransaction hits(cancelledBase);
      auto cached = co_await cache.inodes(hits, ids, width);
      for (const auto &value : cached) CO_ASSERT_OK(value);
      EXPECT_EQ(hits.snapshotReads, 0);
      EXPECT_EQ(hits.readVersions, 0);
    }
  }());
}

TEST_F(TestMetaCache, ReadVersionFailureDoesNotPopulatePointOrListCache) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto ids = inodeIds(3);
    for (auto id : ids)
      writeInode(
          Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now()));
    const auto parent = listParent();
    writeEntries(parent, {"a", "b"});
    kv::FDBTransaction base{kv::fdb::Transaction(db_)};
    CountingReadTransaction txn(base);
    txn.readVersionError = Status(TransactionCode::kRetryable, "injected read version failure");

    auto loaded = co_await cache.inodes(txn, ids, 2);
    for (const auto &value : loaded) CO_ASSERT_ERROR(value, TransactionCode::kRetryable);
    EXPECT_EQ(txn.completedSnapshotReads, 2);
    EXPECT_EQ(txn.readVersions, 1);
    EXPECT_EQ(cache.bytes(), 0);

    CO_ASSERT_ERROR(co_await cache.list(txn, parent, "", 100), TransactionCode::kRetryable);
    EXPECT_GT(txn.completedSnapshotRanges, 0);
    EXPECT_EQ(txn.readVersions, 2);
    EXPECT_EQ(cache.listBytes(), 0);
  }());
}

std::vector<String> orderedListNames(size_t count) {
  std::vector<String> names;
  for (size_t index = 0; index < count; ++index) names.push_back(fmt::format("entry-{:04}", index));
  return names;
}

using test::namesOf;

std::vector<String> slice(const std::vector<String> &names, size_t first, size_t count) {
  return {names.begin() + first, names.begin() + std::min(first + count, names.size())};
}

size_t alignedListCount(int32_t hint) { return ((size_t(hint) + kListPageSize - 1) / kListPageSize) * kListPageSize; }

// Random (cursor, limit) requests over `names`. The cursor cycles through the
// given patterns before falling back to an existing name; "{}" is replaced by a
// random existing name, so "{}-absent" is a cursor between two entries.
std::vector<std::pair<String, int32_t>> randomRequests(const std::vector<String> &names,
                                                       size_t count,
                                                       uint64_t seed,
                                                       std::initializer_list<std::string_view> patterns) {
  std::mt19937_64 random(seed);
  std::uniform_int_distribution<size_t> cursorIndex(0, names.size() - 1);
  std::uniform_int_distribution<int32_t> limit(1, names.size() + 17);
  std::vector<std::pair<String, int32_t>> requests;
  requests.reserve(count);
  for (size_t iteration = 0; iteration < count; ++iteration) {
    const auto &name = names[cursorIndex(random)];
    const auto pattern = iteration % (patterns.size() + 1);
    String cursor =
        pattern < patterns.size() ? fmt::format(fmt::runtime(String(patterns.begin()[pattern])), name) : name;
    requests.emplace_back(std::move(cursor), limit(random));
  }
  return requests;
}

TEST_F(TestMetaCache, ListRangesServeRandomCursorsAndLimitsWithoutFdb) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(96);
    writeEntries(parent, names);
    CO_ASSERT_OK(co_await view->refresh());
    kv::FDBTransaction warmBase{kv::fdb::Transaction(db_)};
    CountingReadTransaction warm(warmBase);
    warm.beforeReadVersion = [&] {
      EXPECT_GT(warm.completedSnapshotRanges, 0);
      EXPECT_EQ(warm.completedSnapshotRanges, warm.snapshotRanges.size());
      EXPECT_EQ(cache.listBytes(), 0);
    };
    String warmCursor;
    std::vector<String> warmedNames;
    while (true) {
      auto page = co_await cache.list(warm, parent, warmCursor, 1000);
      CO_ASSERT_OK(page);
      const auto returned = namesOf(*page);
      warmedNames.insert(warmedNames.end(), returned.begin(), returned.end());
      if (!page->more) break;
      CO_ASSERT_FALSE(returned.empty());
      CO_ASSERT_LE(warmedNames.size(), names.size());
      warmCursor = returned.back();
    }
    EXPECT_EQ(warmedNames, names);
    EXPECT_GT(warm.snapshotRanges.size(), 0);
    EXPECT_EQ(warm.readVersions, 1);
    EXPECT_EQ(directory.reads, 1);
    const auto bytes = cache.listBytes();
    EXPECT_GT(bytes, 0);
    EXPECT_EQ(cache.bytes(), 0);

    std::vector<std::pair<String, int32_t>> requests{
        {"", 1},
        {"", 2},
        {"", 5},
        {"", int32_t(names.size())},
        {"", int32_t(names.size() + 1)},
        {"a-before-first", 11},
        {names.front(), 1},
        {names[1], 11},
        {names[2], 4},
        {names[5] + "-between", 19},
        {names.back(), 1},
        {names.back() + "-after", 7},
        {"zzzz-after-directory", 1000},
    };
    // Exercise every real cursor, including every internal block boundary.
    for (const auto &name : names) {
      requests.emplace_back(name, 1);
      requests.emplace_back(name, 5);
      requests.emplace_back(name + "-between", 17);
    }
    for (auto &request : randomRequests(names, 1000, 0x4c49535443414348ULL, {"", "{}-absent", "zzzz"}))
      requests.push_back(std::move(request));

    const auto directoryReads = directory.reads.load();
    for (size_t index = 0; index < requests.size(); ++index) {
      // Keep the real control permit current, independently of the counted
      // business transaction, even when running under slow instrumentation.
      if (index % 32 == 0) CO_ASSERT_OK(co_await view->refresh());
      const auto &[prev, count] = requests[index];
      SCOPED_TRACE(fmt::format("request={} prev={} limit={}", index, prev, count));
      const size_t first = std::upper_bound(names.begin(), names.end(), prev) - names.begin();
      const auto expected = slice(names, first, alignedListCount(count));
      // A fresh FDB transaction for every request also rules out reuse of an
      // earlier transaction's read-version cache masking backend work.
      kv::FDBTransaction base{kv::fdb::Transaction(db_)};
      CountingReadTransaction txn(base);
      auto page = co_await cache.list(txn, parent, prev, count);
      CO_ASSERT_OK(page);
      EXPECT_EQ(namesOf(*page), expected);
      EXPECT_EQ(page->more, first + expected.size() < names.size());
      CO_ASSERT_EQ(txn.snapshotRanges.size(), 0);
      CO_ASSERT_EQ(txn.readVersions, 0);
      EXPECT_EQ(txn.normalRanges, 0);
    }
    EXPECT_EQ(directory.reads - directoryReads, requests.size());
    EXPECT_EQ(cache.listBytes(), bytes);
  }());
}

TEST_F(TestMetaCache, ListRangeHoleReadsOriginalCursorAndFillsAlignedResponse) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(12);
    writeEntries(parent, names);
    CO_ASSERT_OK(co_await view->refresh());
    kv::FDBTransaction base{kv::fdb::Transaction(db_)};
    CountingReadTransaction txn(base);

    // Leave a hole between the first three names and the last three names.
    auto prefix = co_await cache.list(txn, parent, "", 3);
    CO_ASSERT_OK(prefix);
    EXPECT_EQ(namesOf(*prefix), slice(names, 0, 3));
    EXPECT_TRUE(prefix->more);
    auto tail = co_await cache.list(txn, parent, names[8], 100);
    CO_ASSERT_OK(tail);
    EXPECT_EQ(namesOf(*tail), slice(names, 9, 3));
    EXPECT_FALSE(tail->more);
    CO_ASSERT_EQ(txn.snapshotRanges.size(), 2);

    auto spanning = co_await cache.list(txn, parent, names[0], 9);
    CO_ASSERT_OK(spanning);
    const auto returned = namesOf(*spanning);
    CO_ASSERT_FALSE(returned.empty());
    EXPECT_EQ(returned, slice(names, 1, 9));
    EXPECT_TRUE(spanning->more);
    CO_ASSERT_GE(txn.snapshotRanges.size(), 3);
    EXPECT_EQ(txn.readVersions, 3);
    const auto &read = txn.snapshotRanges[2];
    EXPECT_EQ(read.begin, DirEntry::packKey(parent, names[0]));
    EXPECT_EQ(read.end, kv::TransactionHelper::prefixListEndKey(DirEntry::packKey(parent, "")));
    EXPECT_FALSE(read.beginInclusive);
    EXPECT_FALSE(read.endInclusive);
    EXPECT_EQ(read.limit, 9);
    const auto reads = txn.snapshotRanges.size();

    // Natural short batches are filled before caching. Requests wholly inside
    // the aligned response hit, including an absent-name cursor.
    kv::FDBTransaction hitBase{kv::fdb::Transaction(db_)};
    CountingReadTransaction hits(hitBase);
    auto again = co_await cache.list(hits, parent, names[0], 9);
    CO_ASSERT_OK(again);
    EXPECT_EQ(namesOf(*again), returned);
    EXPECT_TRUE(again->more);
    auto smaller = co_await cache.list(hits, parent, names[0], 4);
    CO_ASSERT_OK(smaller);
    EXPECT_EQ(namesOf(*smaller), slice(names, 1, 6));
    EXPECT_TRUE(smaller->more);
    auto shifted = co_await cache.list(hits, parent, names[3] + "-absent", 5);
    CO_ASSERT_OK(shifted);
    EXPECT_EQ(namesOf(*shifted), slice(names, 4, 6));
    EXPECT_TRUE(shifted->more);
    EXPECT_TRUE(hits.snapshotRanges.empty());
    EXPECT_EQ(hits.readVersions, 0);
    EXPECT_EQ(hits.normalRanges, 0);
    EXPECT_EQ(txn.snapshotRanges.size(), reads);
    EXPECT_EQ(txn.readVersions, 3);
    EXPECT_EQ(txn.normalRanges, 0);
  }());
}

TEST_F(TestMetaCache, ListShortFdbReadsFillAlignedPagesOnOneSnapshot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(41);
    writeEntries(parent, names);

    String cursor;
    std::vector<String> warmedNames;
    size_t warmupReads = 0;
    size_t warmupVersions = 0;
    const int32_t rowCaps[]{1, 2, 4};
    const int32_t limits[]{7, 5, 10};
    for (size_t round = 0;; ++round) {
      CO_ASSERT_LE(round, names.size());
      if (round % 8 == 0) CO_ASSERT_OK(co_await view->refresh());
      // Each response uses one snapshot even when FDB returns many short batches.
      kv::FDBTransaction base{kv::fdb::Transaction(db_)};
      CountingReadTransaction txn(base);
      txn.maxRowsPerRead = rowCaps[round % 3];
      const int32_t limit = limits[round % 3];
      auto page = co_await cache.list(txn, parent, cursor, limit);
      CO_ASSERT_OK(page);
      CO_ASSERT_FALSE(txn.snapshotRanges.empty());
      EXPECT_EQ(txn.readVersions, 1);
      EXPECT_EQ(txn.normalRanges, 0);
      warmupReads += txn.snapshotRanges.size();
      warmupVersions += txn.readVersions;
      const auto returned = namesOf(*page);
      EXPECT_EQ(returned, slice(names, warmedNames.size(), alignedListCount(limit)));
      size_t accumulated = 0;
      for (const auto &read : txn.snapshotRanges) {
        const auto &readCursor = accumulated ? returned[accumulated - 1] : cursor;
        EXPECT_EQ(read.begin, DirEntry::packKey(parent, readCursor));
        EXPECT_FALSE(read.beginInclusive);
        EXPECT_EQ(read.limit, alignedListCount(limit) - accumulated);
        EXPECT_LE(read.returnedCount, size_t(*txn.maxRowsPerRead));
        accumulated += read.returnedCount;
      }
      EXPECT_EQ(accumulated, returned.size());
      EXPECT_EQ(page->more, txn.snapshotRanges.back().hasMore);
      if (page->more) EXPECT_EQ(returned.size() % kListPageSize, 0);
      warmedNames.insert(warmedNames.end(), returned.begin(), returned.end());
      if (!page->more) break;
      CO_ASSERT_FALSE(returned.empty());
      cursor = returned.back();
    }
    EXPECT_EQ(warmedNames, names);
    EXPECT_GT(warmupReads, 1);
    EXPECT_LT(warmupVersions, warmupReads);

    const auto queries =
        randomRequests(names, 500, 0x53484f52544c4953ULL, {"", "{}-absent", "a-before-first", "zzzz-after-last"});
    for (size_t index = 0; index < queries.size(); ++index) {
      if (index % 32 == 0) CO_ASSERT_OK(co_await view->refresh());
      const auto &[prev, count] = queries[index];
      SCOPED_TRACE(fmt::format("short-read warmup, request={} prev={} limit={}", index, prev, count));
      const size_t first = std::upper_bound(names.begin(), names.end(), prev) - names.begin();
      const auto expected = slice(names, first, alignedListCount(count));
      kv::FDBTransaction base{kv::fdb::Transaction(db_)};
      CountingReadTransaction txn(base);
      auto page = co_await cache.list(txn, parent, prev, count);
      CO_ASSERT_OK(page);
      EXPECT_EQ(namesOf(*page), expected);
      EXPECT_EQ(page->more, first + expected.size() < names.size());
      CO_ASSERT_TRUE(txn.snapshotRanges.empty());
      CO_ASSERT_EQ(txn.readVersions, 0);
      EXPECT_EQ(txn.normalRanges, 0);
    }
  }());
}

TEST_F(TestMetaCache, ListOldSnapshotCannotPopulateWithANewerBucketStamp) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(6);
    writeEntries(parent, names);
    const auto oldVersion = version;
    kv::FDBTransaction oldBase{kv::fdb::Transaction(db_)};
    oldBase.setReadVersion(oldVersion);
    CountingReadTransaction old(oldBase);

    const auto inserted = names[1] + "-inserted";
    writeEntry(DirEntry::newFile(parent, inserted, InodeId(2000)));
    CO_ASSERT_GT(version, oldVersion);
    directory.publish(MetaKeyPolicy::listing(parent).bucket(), uint64_t(version));
    CO_ASSERT_OK(co_await view->refresh());

    auto staleSnapshot = co_await cache.list(old, parent, "", 100);
    CO_ASSERT_OK(staleSnapshot);
    EXPECT_EQ(namesOf(*staleSnapshot), names);
    EXPECT_EQ(old.readVersions, 1);
    EXPECT_EQ(directory.reads, 1);  // even a cold miss observes before loading
    EXPECT_EQ(cache.listBytes(), 0);

    kv::FDBTransaction freshBase{kv::fdb::Transaction(db_)};
    CountingReadTransaction fresh(freshBase);
    auto current = co_await cache.list(fresh, parent, "", 100);
    CO_ASSERT_OK(current);
    auto expected = names;
    expected.insert(expected.begin() + 2, inserted);
    EXPECT_EQ(namesOf(*current), expected);
    EXPECT_EQ(fresh.readVersions, 1);
    EXPECT_GT(cache.listBytes(), 0);
    auto hit = co_await cache.list(fresh, parent, "", 100);
    CO_ASSERT_OK(hit);
    EXPECT_EQ(namesOf(*hit), expected);
    EXPECT_EQ(fresh.readVersions, 1);
  }());
}

TEST_F(TestMetaCache, ListWriteDuringFdbLoadInvalidatesTheObservedStamp) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(6);
    writeEntries(parent, names);
    kv::FDBTransaction base{kv::fdb::Transaction(db_)};
    base.setReadVersion(version);
    CountingReadTransaction txn(base);
    const auto bucket = MetaKeyPolicy::listing(parent).bucket();
    const auto inserted = names[1] + "-inserted";
    bool changed = false;
    txn.beforeRange = [&] {
      if (std::exchange(changed, true)) return;
      EXPECT_EQ(directory.reads, 1);
      directory.publish(bucket, meta_cache_directory::kLocked);
      writeEntry(DirEntry::newFile(parent, inserted, InodeId(2000)));
      directory.publish(bucket, uint64_t(version));
    };

    auto raced = co_await cache.list(txn, parent, "", 100);
    CO_ASSERT_OK(raced);
    EXPECT_TRUE(changed);
    EXPECT_EQ(namesOf(*raced), names);
    EXPECT_GT(cache.listBytes(), 0);  // admitted with the earlier stamp
    EXPECT_EQ(directory.reads, 1);    // no post-load RDMA is needed

    kv::FDBTransaction freshBase{kv::fdb::Transaction(db_)};
    CountingReadTransaction fresh(freshBase);
    auto current = co_await cache.list(fresh, parent, "", 100);
    CO_ASSERT_OK(current);
    auto expected = names;
    expected.insert(expected.begin() + 2, inserted);
    EXPECT_EQ(namesOf(*current), expected);
    EXPECT_EQ(fresh.readVersions, 1);  // the old stamp cannot serve a hit
    EXPECT_EQ(directory.reads, 2);
    auto hit = co_await cache.list(fresh, parent, "", 100);
    CO_ASSERT_OK(hit);
    EXPECT_EQ(namesOf(*hit), expected);
    EXPECT_EQ(fresh.readVersions, 1);
  }());
}

TEST_F(TestMetaCache, ListKeepsPinnedRangesWhenAnotherFillCompletesDuringObservation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(9);
    const auto bucket = MetaKeyPolicy::listing(parent).bucket();
    writeEntries(parent, names);
    directory.publish(bucket, uint64_t(version));
    kv::FDBTransaction warm{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await cache.list(warm, parent, "", 100));

    auto expected = names;
    const auto inserted = names[1] + "-inserted";
    expected.insert(expected.begin() + 2, inserted);
    bool replaced = false;
    directory.afterRead = [&] {
      // The outer observation already captured the old stamp. Complete a write
      // and replace every cached block before that observation returns.
      directory.publish(bucket, meta_cache_directory::kLocked);
      writeEntry(DirEntry::newFile(parent, inserted, InodeId(2000)));
      directory.publish(bucket, uint64_t(version));
      kv::FDBTransaction freshBase{kv::fdb::Transaction(db_)};
      CountingReadTransaction fresh(freshBase);
      auto replacement = folly::coro::blockingWait(cache.list(fresh, parent, "", 100));
      ASSERT_OK(replacement);
      EXPECT_EQ(namesOf(*replacement), expected);
      EXPECT_EQ(fresh.readVersions, 1);
      replaced = true;
    };

    // A cache hit must not touch this transaction. In particular, re-looking
    // up the new blocks after observing the old stamp would force a fallback.
    kv::FDBTransaction cancelledBase{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await cancelledBase.cancel());
    CountingReadTransaction cancelled(cancelledBase);
    auto pinned = co_await cache.list(cancelled, parent, "", 100);
    CO_ASSERT_OK(pinned);
    EXPECT_TRUE(replaced);
    EXPECT_EQ(namesOf(*pinned), names);
    EXPECT_FALSE(pinned->more);
    EXPECT_EQ(cancelled.readVersions, 0);
    EXPECT_TRUE(cancelled.snapshotRanges.empty());

    // The delayed old observation must neither erase nor replace the new fill.
    auto current = co_await cache.list(cancelled, parent, "", 100);
    CO_ASSERT_OK(current);
    EXPECT_EQ(namesOf(*current), expected);
    EXPECT_FALSE(current->more);
    EXPECT_EQ(cancelled.readVersions, 0);
    EXPECT_TRUE(cancelled.snapshotRanges.empty());
    EXPECT_EQ(directory.reads, 4);
  }());
}

TEST_F(TestMetaCache, ListNewStampDiscardsUnrequestedOldFragments) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(12);
    writeEntries(parent, names);
    kv::FDBTransaction base{kv::fdb::Transaction(db_)};
    base.setReadVersion(version);
    CountingReadTransaction txn(base);
    CO_ASSERT_OK(co_await cache.list(txn, parent, "", 3));
    const auto prefixBytes = cache.listBytes();
    CO_ASSERT_GT(prefixBytes, 0);
    CO_ASSERT_OK(co_await cache.list(txn, parent, names[8], 3));
    EXPECT_GT(cache.listBytes(), prefixBytes);

    // The changed entry is outside both cached fragments. The old transaction
    // can still read its snapshot but cannot repopulate at the newer stamp.
    writeEntry(DirEntry::newFile(parent, names[5] + "-inserted", InodeId(2000)));
    directory.publish(MetaKeyPolicy::listing(parent).bucket(), uint64_t(version));
    auto prefix = co_await cache.list(txn, parent, "", 3);
    CO_ASSERT_OK(prefix);
    EXPECT_EQ(namesOf(*prefix), slice(names, 0, 3));
    EXPECT_EQ(txn.readVersions, 3);
    EXPECT_EQ(cache.listBytes(), 0);  // the unrequested suffix was discarded too

    kv::FDBTransaction freshBase{kv::fdb::Transaction(db_)};
    CountingReadTransaction fresh(freshBase);
    auto suffix = co_await cache.list(fresh, parent, names[8], 3);
    CO_ASSERT_OK(suffix);
    EXPECT_EQ(namesOf(*suffix), slice(names, 9, 3));
    EXPECT_EQ(fresh.readVersions, 1);
  }());
}

TEST_F(TestMetaCache, ListStableBucketRetainsFragmentsFromDifferentReadVersions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(9);
    writeEntries(parent, names);
    const auto firstVersion = version;
    kv::FDBTransaction firstBase{kv::fdb::Transaction(db_)};
    firstBase.setReadVersion(firstVersion);
    CountingReadTransaction first(firstBase);
    auto prefix = co_await cache.list(first, parent, "", 2);
    CO_ASSERT_OK(prefix);
    EXPECT_EQ(namesOf(*prefix), slice(names, 0, 3));

    // A write elsewhere advances the global snapshot without changing this
    // parent's bucket. Its earlier fragment must survive a later fill.
    writeEntry(DirEntry::newFile(listParent(), "unrelated", InodeId(2000)));
    CO_ASSERT_GT(version, firstVersion);
    kv::FDBTransaction secondBase{kv::fdb::Transaction(db_)};
    secondBase.setReadVersion(version);
    CountingReadTransaction second(secondBase);
    auto middle = co_await cache.list(second, parent, names[2], 2);
    CO_ASSERT_OK(middle);
    EXPECT_EQ(namesOf(*middle), slice(names, 3, 3));
    EXPECT_EQ(second.readVersions, 1);

    kv::FDBTransaction hitBase{kv::fdb::Transaction(db_)};
    CountingReadTransaction hits(hitBase);
    auto joined = co_await cache.list(hits, parent, "", 5);
    CO_ASSERT_OK(joined);
    EXPECT_EQ(namesOf(*joined), slice(names, 0, 6));
    EXPECT_TRUE(joined->more);
    EXPECT_TRUE(hits.snapshotRanges.empty());
    EXPECT_EQ(hits.readVersions, 0);
    EXPECT_EQ(directory.reads, 3);
  }());
}

TEST_F(TestMetaCache, ListLockedAndUnreadableMissesNeverPopulate) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(6);
    writeEntries(parent, names);
    kv::FDBTransaction base{kv::fdb::Transaction(db_)};
    CountingReadTransaction txn(base);
    const auto bucket = MetaKeyPolicy::listing(parent).bucket();

    directory.publish(bucket, meta_cache_directory::kLocked);
    auto locked = co_await cache.list(txn, parent, "", 2);
    CO_ASSERT_OK(locked);
    EXPECT_EQ(namesOf(*locked), slice(names, 0, 3));
    EXPECT_EQ(cache.listBytes(), 0);
    EXPECT_EQ(txn.readVersions, 0);

    directory.publish(bucket, uint64_t(version));
    directory.unavailable = true;
    auto unavailable = co_await cache.list(txn, parent, "", 2);
    CO_ASSERT_OK(unavailable);
    EXPECT_EQ(namesOf(*unavailable), slice(names, 0, 3));
    EXPECT_EQ(cache.listBytes(), 0);
    EXPECT_EQ(txn.readVersions, 0);

    directory.unavailable = false;
    CO_ASSERT_OK(co_await cache.list(txn, parent, "", 2));
    EXPECT_GT(cache.listBytes(), 0);
    EXPECT_EQ(txn.readVersions, 1);
    CO_ASSERT_OK(co_await cache.list(txn, parent, "", 2));
    EXPECT_EQ(txn.readVersions, 1);
  }());
}

TEST_F(TestMetaCache, ListRangesAndEmptyEofAreInvalidatedByParentWrites) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache cache(validator, TestCacheConfig());
    const auto parent = listParent();
    const auto names = orderedListNames(10);
    writeEntries(parent, names);
    CO_ASSERT_OK(co_await view->refresh());
    kv::FDBTransaction base{kv::fdb::Transaction(db_)};
    CountingReadTransaction before(base);
    auto initial = co_await cache.list(before, parent, "", 100);
    CO_ASSERT_OK(initial);
    EXPECT_EQ(namesOf(*initial), names);
    EXPECT_FALSE(initial->more);

    const auto inserted = names[3] + "-inserted";
    writeEntry(DirEntry::newFile(parent, inserted, InodeId(2000)));
    directory.publish(MetaKeyPolicy::listing(parent).bucket(), uint64_t(version));
    CO_ASSERT_OK(co_await view->refresh());
    kv::FDBTransaction changed{kv::fdb::Transaction(db_)};
    CountingReadTransaction after(changed);
    auto grown = co_await cache.list(after, parent, names[2], 100);
    CO_ASSERT_OK(grown);
    auto expected = slice(names, 3, names.size());
    expected.insert(expected.begin() + 1, inserted);
    EXPECT_EQ(namesOf(*grown), expected);
    EXPECT_FALSE(grown->more);
    EXPECT_EQ(after.snapshotRanges.size(), 1);
    EXPECT_EQ(after.readVersions, 1);
    auto again = co_await cache.list(after, parent, names[2], 100);
    EXPECT_EQ(namesOf(*again), expected);
    EXPECT_FALSE(again->more);
    auto pastEnd = co_await cache.list(after, parent, names.back(), 1);
    CO_ASSERT_OK(pastEnd);
    EXPECT_TRUE(pastEnd->entries.empty());
    EXPECT_FALSE(pastEnd->more);
    EXPECT_EQ(after.snapshotRanges.size(), 1);
    EXPECT_EQ(after.readVersions, 1);

    const auto empty = listParent();
    auto none = co_await cache.list(after, empty, "", 3);
    CO_ASSERT_OK(none);
    EXPECT_TRUE(none->entries.empty());
    EXPECT_FALSE(none->more);
    const auto rangeReads = after.snapshotRanges.size();
    const auto versionReads = after.readVersions;
    const auto directoryReads = directory.reads.load();
    for (const String &prev : {String(""), String("a"), String("zzzz")}) {
      auto cachedEmpty = co_await cache.list(after, empty, prev, 7);
      CO_ASSERT_OK(cachedEmpty);
      EXPECT_TRUE(cachedEmpty->entries.empty());
      EXPECT_FALSE(cachedEmpty->more);
    }
    EXPECT_EQ(directory.reads - directoryReads, 3);
    EXPECT_EQ(after.snapshotRanges.size(), rangeReads);
    EXPECT_EQ(after.readVersions, versionReads);

    // An EOF-only cache block is still a dependency: a later insertion must
    // invalidate its proof of absence for arbitrary cursors inside that block.
    writeEntry(DirEntry::newFile(empty, "middle", InodeId(2001)));
    directory.publish(MetaKeyPolicy::listing(empty).bucket(), uint64_t(version));
    CO_ASSERT_OK(co_await view->refresh());
    kv::FDBTransaction created{kv::fdb::Transaction(db_)};
    CountingReadTransaction populated(created);
    auto visible = co_await cache.list(populated, empty, "a", 7);
    CO_ASSERT_OK(visible);
    EXPECT_EQ(namesOf(*visible), std::vector<String>{"middle"});
    EXPECT_FALSE(visible->more);
    EXPECT_EQ(populated.snapshotRanges.size(), 1);
    EXPECT_EQ(populated.readVersions, 1);
    auto afterLast = co_await cache.list(populated, empty, "zzzz", 7);
    CO_ASSERT_OK(afterLast);
    EXPECT_TRUE(afterLast->entries.empty());
    EXPECT_FALSE(afterLast->more);
    EXPECT_EQ(populated.snapshotRanges.size(), 1);
    EXPECT_EQ(populated.readVersions, 1);
    EXPECT_EQ(populated.normalRanges, 0);
  }());
}

TEST_F(TestMetaCache, FdbAuditDetectsUntrackedInodeWriteButAcceptsConcurrentPublication) {
  MetaCache::ExpectAuditMismatch expectMismatch;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    // Audits read each request's own transaction; no separate engine is needed.
    MetaCache cache(validator, TestCacheConfig());
    cache.setAuditOptions(1.0, 64);
    const auto id = inodeIds(1).front();
    auto inode =
        Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now());
    inode.nlink = 1;
    writeInode(inode);
    kv::FDBTransaction fill{kv::fdb::Transaction(db_)};
    CO_ASSERT_TRUE(co_await cache.inode(fill, id));

    // The hit first validates the old word. A legitimate remote commit then
    // changes both FDB and that word before the audit fixes the request's
    // still-lazy read version.
    directory.afterRead = [&] {
      inode.nlink = 2;
      writeInode(inode);
      directory.publish(Dependency::point(inode.packKey()).bucket(), uint64_t(version));
    };
    kv::FDBTransaction concurrent{kv::fdb::Transaction(db_)};
    CO_ASSERT_TRUE(co_await cache.inode(concurrent, id));
    EXPECT_FALSE(cache.auditFused());
    kv::FDBTransaction afterPublication{kv::fdb::Transaction(db_)};
    auto published = co_await cache.inode(afterPublication, id);
    CO_ASSERT_OK(published);
    CO_ASSERT_TRUE(published->value);
    EXPECT_EQ(published->value->nlink, 2);
    EXPECT_FALSE(cache.auditFused());

    // Deliberately bypass write tracking through the fixture's test-only
    // transaction. An unchanged directory now proves a real disagreement.
    inode.nlink = 3;
    writeInode(inode);
    kv::FDBTransaction afterCorruption{kv::fdb::Transaction(db_)};
    CO_ASSERT_ERROR(co_await cache.inode(afterCorruption, id), TransactionCode::kRetryable);
    EXPECT_TRUE(cache.auditFused());

    inode.nlink = 4;
    writeInode(inode);
    const auto directoryReads = directory.reads.load();
    kv::FDBTransaction afterFuse{kv::fdb::Transaction(db_)};
    auto uncached = co_await cache.inode(afterFuse, id);
    CO_ASSERT_OK(uncached);
    CO_ASSERT_TRUE(uncached->value);
    EXPECT_EQ(uncached->value->nlink, 4);
    EXPECT_FALSE(uncached->hit);
    EXPECT_EQ(directory.reads.load(), directoryReads);
  }());
}

TEST_F(TestMetaCache, FdbAuditFailsStaleNegativeEntryAndEmptyListingReads) {
  MetaCache::ExpectAuditMismatch expectMismatch;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    Validator validator(directory, *view);
    MetaCache entries(validator, TestCacheConfig());
    MetaCache listing(validator, TestCacheConfig());
    entries.setAuditOptions(1.0, 64);
    listing.setAuditOptions(1.0, 64);
    const auto parent = listParent();
    const auto name = dirEntryName(parent);
    kv::FDBTransaction fill{kv::fdb::Transaction(db_)};
    auto absent = co_await entries.dirEntry(fill, parent, name);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value);
    auto empty = co_await listing.list(fill, parent, "", 3);
    CO_ASSERT_OK(empty);
    EXPECT_TRUE(empty->entries.empty());
    EXPECT_FALSE(empty->more);

    const auto entry = DirEntry::newFile(parent, name, inodeIds(1).front());
    writeEntry(entry);  // Simulate a writer that omitted both point and prefix registration.
    kv::FDBTransaction after{kv::fdb::Transaction(db_)};
    CO_ASSERT_ERROR(co_await entries.dirEntry(after, parent, name), TransactionCode::kRetryable);
    EXPECT_TRUE(entries.auditFused());
    CO_ASSERT_ERROR(co_await listing.list(after, parent, "", 3), TransactionCode::kRetryable);
    EXPECT_TRUE(listing.auditFused());

    kv::FDBTransaction retry{kv::fdb::Transaction(db_)};
    auto present = co_await entries.dirEntry(retry, parent, name);
    CO_ASSERT_OK(present);
    CO_ASSERT_TRUE(present->value);
    EXPECT_EQ(present->value->id, entry.id);
    auto populated = co_await listing.list(retry, parent, "", 3);
    CO_ASSERT_OK(populated);
    EXPECT_EQ(namesOf(*populated), std::vector<String>{name});
    EXPECT_FALSE(populated->more);
  }());
}

TEST(TestMetaKeyPolicy, OnlyInodeAndDirEntryKeysInvalidate) {
  std::vector<Dependency> out;

  const auto inodeKey = Inode::packKey(InodeId(42));
  MetaKeyPolicy::dependenciesOf(inodeKey, out);
  ASSERT_EQ(out.size(), 1);
  EXPECT_EQ(out.front().kind, Dependency::Kind::Point);
  EXPECT_EQ(out.front().key, inodeKey);

  // A directory entry also invalidates the listing of its parent.
  out.clear();
  const auto entryKey = DirEntry::packKey(InodeId(7), "name");
  MetaKeyPolicy::dependenciesOf(entryKey, out);
  ASSERT_EQ(out.size(), 2);
  EXPECT_EQ(out[0].kind, Dependency::Kind::Point);
  EXPECT_EQ(out[0].key, entryKey);
  EXPECT_EQ(out[1].kind, Dependency::Kind::Prefix);
  EXPECT_EQ(out[1].key, entryKey.substr(0, 12));
  EXPECT_EQ(out[1].bucket(), MetaKeyPolicy::listing(InodeId(7)).bucket());

  // Never cached: sessions, idempotent records, everything else.
  for (const auto &key : {String("INOS-anything"), String("MetaIdempotent/1"), String("INOD")}) {
    out.clear();
    MetaKeyPolicy::dependenciesOf(key, out);
    EXPECT_TRUE(out.empty()) << key;
  }
}

}  // namespace
}  // namespace hf3fs::meta::server
