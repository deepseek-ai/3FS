#include <algorithm>
#include <array>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "common/kv/mem/MemKVEngine.h"
#include "meta/base/Config.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta/ListTestHelpers.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {
namespace {

using meta_cache_directory::Dependency;
using meta_cache_directory::client::ControlView;
using meta_cache_directory::client::Validator;

struct AuditReads {
  size_t versions = 0;
  size_t points = 0;
  size_t ranges = 0;
  std::optional<int64_t> versionOverride;
  bool versionError = false;
  bool pointError = false;
  bool rangeError = false;
  bool forceMoreAtLimit = false;
  std::optional<int32_t> rangeLimit;
  std::function<CoTask<void>()> beforePoint;
};

// A request transaction whose MemKV snapshot, like a lazy FDB transaction's
// read version, is fixed by its first use: audits on it take their snapshot
// after the cached handle was selected, and later reads share that snapshot.
class AuditReadTransaction final : public IReadOnlyTransaction {
 public:
  AuditReadTransaction(kv::IKVEngine &engine, AuditReads &reads)
      : engine_(engine),
        reads_(reads) {}

  void setReadVersion(int64_t version) override { base().setReadVersion(version); }
  CoTryTask<int64_t> getReadVersion() override {
    ++reads_.versions;
    if (reads_.versionError) co_return makeError(TransactionCode::kRetryable, "injected audit GRV failure");
    if (reads_.versionOverride) co_return *reads_.versionOverride;
    co_return co_await base().getReadVersion();
  }
  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    ++reads_.points;
    if (reads_.beforePoint) {
      auto hook = std::exchange(reads_.beforePoint, {});
      co_await hook();
    }
    if (reads_.pointError) co_return makeError(TransactionCode::kRetryable, "injected audit read failure");
    co_return co_await base().snapshotGet(key);
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    ++reads_.ranges;
    if (reads_.rangeError) co_return makeError(TransactionCode::kRetryable, "injected audit range failure");
    const auto backendLimit = reads_.rangeLimit ? std::min(limit, *reads_.rangeLimit) : limit;
    auto result = co_await base().snapshotGetRange(begin, end, backendLimit);
    if (result && reads_.forceMoreAtLimit && result->kvs.size() == size_t(backendLimit)) result->hasMore = true;
    co_return std::move(result);
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    co_return co_await snapshotGetRange(begin, end, limit);
  }
  CoTryTask<void> cancel() override { co_return co_await base().cancel(); }
  void reset() override { base().reset(); }

 private:
  IReadOnlyTransaction &base() {
    if (!base_) base_ = engine_.createReadonlyTransaction();
    return *base_;
  }

  kv::IKVEngine &engine_;
  std::unique_ptr<IReadOnlyTransaction> base_;
  AuditReads &reads_;
};

// Records the level of every log message, to check how a mismatch is reported.
class LevelCapture final : public folly::LogHandler {
 public:
  void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
    if (message.getMessage().find("audit mismatch") != std::string::npos)
      levels_.wlock()->push_back(message.getLevel());
  }
  void flush() override {}
  folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("meta_cache_audit_test"); }
  std::vector<folly::LogLevel> levels() const { return *levels_.rlock(); }

 private:
  folly::Synchronized<std::vector<folly::LogLevel>> levels_;
};

class TestMetaCacheAudit : public ::testing::Test {
 protected:
  // These tests corrupt the cache on purpose: the mismatch is expected.
  MetaCache::ExpectAuditMismatch expectMismatch_;
  void SetUp() override {
    // Every fixture owns a fresh MemKV with no outstanding permits or writers.
    // Activate with zero lifecycle delays, then use the regular store below to
    // grant five-second read permits throughout the audit. No lifecycle timing
    // is exercised here; its TTL-to-transition-wait invariant remains intact.
    auto startupStore = meta_cache_directory::ControlStore::forTesting(engine);
    auto active = folly::coro::blockingWait(meta_cache_directory::activate(startupStore, directory.descriptor));
    ASSERT_TRUE(active) << active.error().describe();
    auto refreshed = folly::coro::blockingWait(view.refresh());
    ASSERT_TRUE(refreshed) << refreshed.error().describe();
    // No engine: audits read through the request transactions themselves.
    cache = std::make_unique<MetaCache>(validator, TestCacheConfig());
    cache->setAuditOptions(1.0, 64);
    CollectedSamples discard;
  }

  static InodeId inodeId(uint64_t first = 1) {
    for (uint64_t id = first;; ++id)
      if (meta_cache_directory::Layout::shardFor(Dependency::point(Inode::packKey(InodeId(id))).bucket()) == 0)
        return InodeId(id);
  }
  static InodeId listParent() {
    for (uint64_t id = 1;; ++id)
      if (meta_cache_directory::Layout::shardFor(MetaKeyPolicy::listing(InodeId(id)).bucket()) == 0) return InodeId(id);
  }
  static String entryName(InodeId parent) {
    for (size_t index = 0;; ++index) {
      auto name = "entry-" + std::to_string(index);
      if (meta_cache_directory::Layout::shardFor(Dependency::point(DirEntry::packKey(parent, name)).bucket()) == 0)
        return name;
    }
  }
  static Inode makeInode(InodeId id, uint32_t nlink = 1) {
    auto inode =
        Inode::newFile(id, Acl::root(), meta::Layout::newEmpty(ChainTableId(1), 512 << 10, 1), UtcClock::now());
    inode.nlink = nlink;
    return inode;
  }

  // Deliberate backend fault injection, below transaction write guards: model
  // a corrupt value or an external writer that omitted directory registration.
  // The production transaction API exposes no switch to bypass those guards.
  void corrupt(const String &key, std::optional<String> value) {
    auto version = engine.getKV().commit(engine.getKV().version(), {}, {}, {{key, std::move(value)}}, {});
    ASSERT_TRUE(version) << version.error().describe();
  }
  void writeInode(InodeId id, uint32_t nlink = 1) {
    const auto inode = makeInode(id, nlink);
    corrupt(inode.packKey(), serde::serialize(inode.data()));
  }
  void writeEntry(InodeId parent, const String &name, InodeId id = InodeId(1234)) {
    const auto entry = DirEntry::newFile(parent, name, id);
    corrupt(entry.packKey(), serde::serialize(entry.data()));
  }
  void publishPoint(std::string_view key) {
    directory.publish(Dependency::point(key).bucket(), engine.getKV().version());
  }
  void publishList(InodeId parent) {
    directory.publish(MetaKeyPolicy::listing(parent).bucket(), engine.getKV().version());
  }

  // A request transaction recording into `reads`; its snapshot is fixed lazily.
  std::unique_ptr<AuditReadTransaction> reader() { return std::make_unique<AuditReadTransaction>(engine, reads); }

  kv::MemKVEngine engine;
  AuditReads reads;
  meta_cache_directory::ControlStore store{meta_cache_directory::ControlStore::forTesting(engine, 5_s, 10_s)};
  meta_cache_directory::test::MemoryDirectory directory;
  ControlView view{store};
  Validator validator{directory, view};
  std::unique_ptr<MetaCache> cache;
};

TEST(TestMetaCacheAuditConfig, ValidatesHotUpdatedRateAndConcurrency) {
  MetaCacheConfig config;
  EXPECT_DOUBLE_EQ(config.audit_sample_rate(), 0.05);
  EXPECT_EQ(config.audit_max_concurrency(), 64);
  ASSERT_TRUE(config.update(toml::parse("audit_sample_rate = 0.0\naudit_max_concurrency = 1"), true));
  EXPECT_DOUBLE_EQ(config.audit_sample_rate(), 0.0);
  EXPECT_EQ(config.audit_max_concurrency(), 1);
  ASSERT_TRUE(config.update(toml::parse("audit_sample_rate = 1.0\naudit_max_concurrency = 8"), true));
  EXPECT_DOUBLE_EQ(config.audit_sample_rate(), 1.0);
  EXPECT_EQ(config.audit_max_concurrency(), 8);
  EXPECT_FALSE(config.set_audit_sample_rate(-0.01));
  EXPECT_FALSE(config.set_audit_sample_rate(1.01));
  EXPECT_FALSE(config.set_audit_sample_rate(std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(config.set_audit_max_concurrency(0));
}

TEST_F(TestMetaCacheAudit, CountsRetainedValuesUntilRemovedOrDestroyed) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    cache->setAuditOptions(0.0, 64);
    const auto id = inodeId();
    const auto parent = listParent();
    const auto name = entryName(parent);
    // Another name whose bucket is also on the active shard, never written.
    String missing;
    for (size_t index = 0; missing.empty(); ++index) {
      auto candidate = "missing-" + std::to_string(index);
      if (meta_cache_directory::Layout::shardFor(Dependency::point(DirEntry::packKey(parent, candidate)).bucket()) == 0)
        missing = std::move(candidate);
    }
    writeInode(id);
    writeEntry(parent, name);
    auto txn = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*txn, id));
    CO_ASSERT_TRUE(co_await cache->dirEntry(*txn, parent, name));
    CO_ASSERT_OK(co_await cache->dirEntry(*txn, parent, missing));
    // A missing inode is never cached; a missing directory entry is.
    CO_ASSERT_OK(co_await cache->inode(*txn, inodeId(id.u64() + 1)));
    const CollectedSamples samples;
    EXPECT_EQ(samples.byTag("meta_cache.entries"),
              (std::map<String, int64_t>{{"dentry", 1}, {"inode", 1}, {"negative", 1}}));
    EXPECT_EQ(samples.sum("meta_cache.bytes"), int64_t(cache->bytes()));

    const std::array<String, 1> keys{DirEntry::packKey(parent, missing)};
    cache->erase(keys);
    EXPECT_EQ(CollectedSamples().byTag("meta_cache.entries"), (std::map<String, int64_t>{{"dentry", 1}, {"inode", 1}}));
  }());
  // The counters are process-wide: a destroyed cache takes back what it held.
  cache.reset();
  const CollectedSamples after;
  EXPECT_EQ(after.sum("meta_cache.entries"), 0);
  EXPECT_EQ(after.sum("meta_cache.bytes"), 0);
}

TEST_F(TestMetaCacheAudit, DisabledSamplingMakesNoBackingReadsAndCanBeEnabledLive) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    writeInode(id, 2);
    cache->setAuditOptions(0.0, 64);
    auto fresh = reader();
    auto unsampled = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(unsampled);
    CO_ASSERT_TRUE(unsampled->value);
    EXPECT_EQ(unsampled->value->nlink, 1);
    EXPECT_EQ(reads.points, 0);
    EXPECT_EQ(reads.versions, 0);
    EXPECT_FALSE(cache->auditFused());

    cache->setAuditOptions(1.0, 64);
    CO_ASSERT_ERROR(co_await cache->inode(*fresh, id), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    auto retried = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(retried);
    CO_ASSERT_TRUE(retried->value);
    EXPECT_EQ(retried->value->nlink, 2);
    EXPECT_FALSE(retried->hit);
    // The audit and the retry after the fuse both read the request transaction.
    EXPECT_EQ(reads.points, 2);
  }());
}

TEST_F(TestMetaCacheAudit, MismatchTripsPersistentFuseAndAllLaterReadsUseBackingStore) {
  auto *category = folly::LoggerDB::get().getCategory("");
  auto handlers = category->getHandlers();
  SCOPE_EXIT { category->replaceHandlers(std::move(handlers)); };
  auto logs = std::make_shared<LevelCapture>();
  category->addHandler(logs);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    const auto parent = listParent();
    const auto name = entryName(parent);
    writeInode(id);
    writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    CO_ASSERT_TRUE(co_await cache->dirEntry(*fill, parent, name));
    CO_ASSERT_TRUE(co_await cache->list(*fill, parent, "", 3));
    writeInode(id, 2);
    auto fresh = engine.createReadonlyTransaction();
    CO_ASSERT_ERROR(co_await cache->inode(*fresh, id), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    EXPECT_EQ(CollectedSamples().audited("inode"), 1);
    // A mismatch is a bug: DFATAL, lowered to CRITICAL only while expected.
    EXPECT_EQ(logs->levels(), std::vector<folly::LogLevel>{folly::LogLevel::CRITICAL});

    writeInode(id, 3);
    corrupt(DirEntry::packKey(parent, name), std::nullopt);
    cache->setAuditOptions(0.0, 64);  // A hot update must not reset a confirmed failure.
    const auto validations = directory.reads.load();
    AuditReads calls;
    AuditReadTransaction after(engine, calls);
    auto inode = co_await cache->inode(after, id);
    CO_ASSERT_OK(inode);
    CO_ASSERT_TRUE(inode->value);
    EXPECT_EQ(inode->value->nlink, 3);
    auto entry = co_await cache->dirEntry(after, parent, name);
    CO_ASSERT_OK(entry);
    EXPECT_FALSE(entry->value);
    auto listing = co_await cache->list(after, parent, "", 3);
    CO_ASSERT_OK(listing);
    EXPECT_TRUE(listing->entries.empty());
    EXPECT_FALSE(listing->more);
    EXPECT_GE(calls.points, 2);
    EXPECT_GT(calls.ranges, 0);
    EXPECT_EQ(directory.reads, validations);
    CollectedSamples later;
    EXPECT_EQ(later.audited(), 0);
    EXPECT_TRUE(cache->auditFused());
  }());
}

TEST_F(TestMetaCacheAudit, NegativeEntryDetectsMissingInvalidation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    const auto name = entryName(parent);
    auto fill = engine.createReadonlyTransaction();
    auto absent = co_await cache->dirEntry(*fill, parent, name);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value);
    writeEntry(parent, name);
    auto fresh = engine.createReadonlyTransaction();
    CO_ASSERT_ERROR(co_await cache->dirEntry(*fresh, parent, name), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    EXPECT_EQ(CollectedSamples().audited("negative"), 1);
    auto present = co_await cache->dirEntry(*fresh, parent, name);
    CO_ASSERT_OK(present);
    CO_ASSERT_TRUE(present->value);
    EXPECT_EQ(present->value->id, InodeId(1234));
  }());
}

TEST_F(TestMetaCacheAudit, DeletedInodeAndChangedDentryAreDetected) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    corrupt(Inode::packKey(id), std::nullopt);
    auto fresh = engine.createReadonlyTransaction();
    CO_ASSERT_ERROR(co_await cache->inode(*fresh, id), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());

    MetaCache entries(validator, TestCacheConfig());
    entries.setAuditOptions(1.0, 64);
    const auto parent = listParent();
    const auto name = entryName(parent);
    writeEntry(parent, name, InodeId(1));
    fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await entries.dirEntry(*fill, parent, name));
    writeEntry(parent, name, InodeId(2));
    fresh = engine.createReadonlyTransaction();
    CO_ASSERT_ERROR(co_await entries.dirEntry(*fresh, parent, name), TransactionCode::kRetryable);
    EXPECT_TRUE(entries.auditFused());
  }());
}

TEST_F(TestMetaCacheAudit, MixedBatchFailsOnlyTheMismatchedHit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto first = inodeId();
    const auto second = inodeId(first.u64() + 1);
    const auto missing = inodeId(second.u64() + 1);
    writeInode(first);
    writeInode(second);
    writeInode(missing);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, first));
    CO_ASSERT_TRUE(co_await cache->inode(*fill, second));
    writeInode(second, 2);
    const std::array ids{first, second, missing};
    AuditReads calls;
    AuditReadTransaction fresh(engine, calls);
    auto batch = co_await cache->inodes(fresh, ids, 2);
    CO_ASSERT_EQ(batch.size(), ids.size());
    CO_ASSERT_ERROR(batch[1], TransactionCode::kRetryable);
    for (size_t index : {0, 2}) {
      CO_ASSERT_OK(batch[index]);
      CO_ASSERT_TRUE(batch[index]->value);
      EXPECT_EQ(batch[index]->value->id, ids[index]);
      EXPECT_EQ(batch[index]->value->nlink, 1);
      EXPECT_EQ(batch[index]->hit, index == 0);
    }
    EXPECT_TRUE(cache->auditFused());
    EXPECT_EQ(calls.points, 3);  // Two hit audits and the miss.
  }());
}

TEST_F(TestMetaCacheAudit, MatchingPointsNegativeEntriesAndShortListReadsDoNotFuse) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    const auto parent = listParent();
    const auto missing = entryName(parent);
    writeInode(id);
    for (const auto &name : {"a", "b", "c", "d"}) writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    CO_ASSERT_TRUE(co_await cache->dirEntry(*fill, parent, missing));
    CO_ASSERT_TRUE(co_await cache->list(*fill, parent, "", 3));
    AuditReads calls;
    calls.rangeLimit = 1;  // FDB may return short pages while hasMore is true.
    AuditReadTransaction fresh(engine, calls);
    CO_ASSERT_TRUE(co_await cache->inode(fresh, id));
    auto absent = co_await cache->dirEntry(fresh, parent, missing);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->value);
    auto listing = co_await cache->list(fresh, parent, "", 3);
    CO_ASSERT_OK(listing);
    EXPECT_EQ(test::namesOf(*listing), (std::vector<String>{"a", "b", "c"}));
    EXPECT_TRUE(listing->more);
    EXPECT_FALSE(cache->auditFused());
    // Every audit read, and only those, went to the request transaction.
    EXPECT_EQ(calls.points, 2);
    EXPECT_GE(calls.ranges, 4);
    CollectedSamples samples;
    EXPECT_EQ(samples.audited("inode"), 1);
    EXPECT_EQ(samples.audited("negative"), 1);
    EXPECT_EQ(samples.audited("list"), 1);
  }());
}

TEST_F(TestMetaCacheAudit, ConcurrentPointUpdateInvalidatesAuditInsteadOfReportingMismatch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    // The initial directory read returns its old word, then the writer commits.
    // The request snapshot, first taken by the audit, therefore sees different
    // bytes, while the second directory validation observes the completed,
    // legitimate update.
    directory.afterRead = [&] {
      writeInode(id, 2);
      publishPoint(Inode::packKey(id));
    };
    auto racing = co_await cache->inode(*reader(), id);
    CO_ASSERT_OK(racing);
    CO_ASSERT_TRUE(racing->value);
    EXPECT_FALSE(cache->auditFused());
    CollectedSamples samples;
    EXPECT_EQ(samples.audited("inode"), 1);
    auto fresh = engine.createReadonlyTransaction();
    auto after = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(after);
    CO_ASSERT_TRUE(after->value);
    EXPECT_EQ(after->value->nlink, 2);
  }());
}

TEST_F(TestMetaCacheAudit, LockedAndUnavailableRevalidationAreInconclusive) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    writeInode(id, 2);
    auto fresh = engine.createReadonlyTransaction();
    directory.afterRead = [&] { directory.unavailable = true; };
    CO_ASSERT_TRUE(co_await cache->inode(*fresh, id));
    EXPECT_FALSE(cache->auditFused());
    directory.unavailable = false;
    const auto bucket = Dependency::point(Inode::packKey(id)).bucket();
    directory.afterRead = [&] { directory.publish(bucket, meta_cache_directory::kLocked); };
    CO_ASSERT_TRUE(co_await cache->inode(*fresh, id));
    EXPECT_FALSE(cache->auditFused());
    CollectedSamples samples;
    EXPECT_EQ(samples.audited("inode"), 2);
  }());
}

TEST_F(TestMetaCacheAudit, AuditErrorsAndOlderSnapshotNeverTripFuseOrLeakConcurrencySlot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto id = inodeId();
    writeInode(id);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, id));
    cache->setAuditOptions(1.0, 1);
    writeInode(id, 2);
    auto fresh = reader();
    reads.versionError = true;
    CO_ASSERT_TRUE(co_await cache->inode(*fresh, id));
    EXPECT_FALSE(cache->auditFused());
    reads.versionError = false;
    reads.pointError = true;
    CO_ASSERT_TRUE(co_await cache->inode(*fresh, id));
    EXPECT_FALSE(cache->auditFused());
    reads.pointError = false;
    reads.versionOverride = 0;  // A request snapshot fixed before the cached value was read.
    CO_ASSERT_TRUE(co_await cache->inode(*fresh, id));
    EXPECT_FALSE(cache->auditFused());
    reads.versionOverride.reset();
    CO_ASSERT_ERROR(co_await cache->inode(*fresh, id), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    auto retried = co_await cache->inode(*fresh, id);
    CO_ASSERT_OK(retried);
    CO_ASSERT_TRUE(retried->value);
    EXPECT_EQ(retried->value->nlink, 2);
    // The failed read, the final audit and the retry after the fuse.
    EXPECT_EQ(reads.points, 3);
    CollectedSamples samples;
    // Two failed reads, one older snapshot and the final mismatch.
    EXPECT_EQ(samples.audited("inode"), 4);
  }());
}

TEST_F(TestMetaCacheAudit, ConcurrentAuditLimitSkipsExcessHitsAndReleasesSlot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto first = inodeId();
    const auto second = inodeId(first.u64() + 1);
    writeInode(first);
    writeInode(second);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->inode(*fill, first));
    CO_ASSERT_TRUE(co_await cache->inode(*fill, second));
    writeInode(second, 2);
    cache->setAuditOptions(1.0, 1);
    folly::coro::Baton entered, release;
    reads.beforePoint = [&]() -> CoTask<void> {
      entered.post();
      co_await release;
    };
    auto firstRead = reader();
    auto secondRead = engine.createReadonlyTransaction();
    auto held = [&]() -> CoTask<void> { CO_ASSERT_TRUE(co_await cache->inode(*firstRead, first)); };
    auto excess = [&]() -> CoTask<void> {
      co_await entered;
      auto skipped = co_await cache->inode(*secondRead, second);
      release.post();  // Release even if an assertion below fails.
      CO_ASSERT_OK(skipped);
      CO_ASSERT_TRUE(skipped->value);
      EXPECT_EQ(skipped->value->nlink, 1);
      EXPECT_EQ(reads.points, 1);
      EXPECT_FALSE(cache->auditFused());
    };
    co_await folly::coro::collectAll(held(), excess());
    EXPECT_FALSE(cache->auditFused());
    CO_ASSERT_ERROR(co_await cache->inode(*secondRead, second), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    CollectedSamples samples;
    // The skipped hit was not audited.
    EXPECT_EQ(samples.audited("inode"), 2);
  }());
}

struct ListCorruption {
  std::vector<String> initial;
  std::vector<String> removed;
  std::vector<String> added;
  std::vector<String> expected;
  bool more = false;
};

class TestMetaCacheListAudit : public TestMetaCacheAudit, public ::testing::WithParamInterface<ListCorruption> {};

TEST_P(TestMetaCacheListAudit, DetectsMissingExtraAndEofCorruption) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto &scenario = GetParam();
    const auto parent = listParent();
    for (const auto &name : scenario.initial) writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->list(*fill, parent, "", 3));
    for (const auto &name : scenario.removed) corrupt(DirEntry::packKey(parent, name), std::nullopt);
    for (const auto &name : scenario.added) writeEntry(parent, name);
    auto fresh = engine.createReadonlyTransaction();
    CO_ASSERT_ERROR(co_await cache->list(*fresh, parent, "", 3), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    EXPECT_EQ(CollectedSamples().audited("list"), 1);
    auto retried = co_await cache->list(*fresh, parent, "", 3);
    CO_ASSERT_OK(retried);
    EXPECT_EQ(test::namesOf(*retried), scenario.expected);
    EXPECT_EQ(retried->more, scenario.more);
    EXPECT_FALSE(retried->hit);
  }());
}

INSTANTIATE_TEST_SUITE_P(Corruption,
                         TestMetaCacheListAudit,
                         ::testing::Values(ListCorruption{{"a", "c"}, {}, {"b"}, {"a", "b", "c"}},
                                           ListCorruption{{"a", "b", "c"}, {"b"}, {}, {"a", "c"}},
                                           ListCorruption{{"a", "b", "c"}, {}, {"d"}, {"a", "b", "c"}, true},
                                           ListCorruption{{}, {}, {"a"}, {"a"}},
                                           ListCorruption{{"a"}, {"a"}, {}, {}}));

TEST_F(TestMetaCacheAudit, SplitListBlocksRetainTheirPayloadReadVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    for (const auto &name : {"a", "b", "c", "d", "e", "f"}) writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->list(*fill, parent, "", 6));
    // The parent stamp predates these payloads. Comparing with a snapshot
    // newer than that stamp but older than the block's data is inconclusive.
    reads.versionOverride = engine.getKV().version() - 1;
    auto fresh = reader();
    auto checked = co_await cache->list(*fresh, parent, "c", 3);
    CO_ASSERT_OK(checked);
    EXPECT_EQ(test::namesOf(*checked), (std::vector<String>{"d", "e", "f"}));
    EXPECT_FALSE(cache->auditFused());
    EXPECT_EQ(reads.versions, 1);
    EXPECT_EQ(reads.ranges, 0);
    CollectedSamples samples;
    EXPECT_EQ(samples.audited("list"), 1);
  }());
}

TEST_F(TestMetaCacheAudit, ListRawValueChangesAreDetectedAcrossArbitraryCursor) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    for (const auto &name : {"a", "b", "c", "d", "e", "f"}) writeEntry(parent, name);
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->list(*fill, parent, "", 6));
    writeEntry(parent, "d", InodeId(5678));
    auto fresh = engine.createReadonlyTransaction();
    CO_ASSERT_ERROR(co_await cache->list(*fresh, parent, "b-absent", 3), TransactionCode::kRetryable);
    EXPECT_TRUE(cache->auditFused());
    auto retried = co_await cache->list(*fresh, parent, "b-absent", 3);
    CO_ASSERT_OK(retried);
    EXPECT_EQ(test::namesOf(*retried), (std::vector<String>{"c", "d", "e"}));
    CO_ASSERT_EQ(retried->entries.size(), 3);
    EXPECT_EQ(retried->entries[1].id, InodeId(5678));
    EXPECT_TRUE(retried->more);
  }());
}

TEST_F(TestMetaCacheAudit, ConservativeMoreHintAtScanLimitDoesNotReportMismatch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    for (const auto &name : {"a", "b", "c"}) writeEntry(parent, name);
    AuditReads fillReads;
    fillReads.forceMoreAtLimit = true;
    AuditReadTransaction fill(engine, fillReads);
    auto initial = co_await cache->list(fill, parent, "", 3);
    CO_ASSERT_OK(initial);
    // Model an FDB scan that stops exactly at its row limit without proving
    // EOF. The audit reads the real EOF from the same data.
    EXPECT_TRUE(initial->more);
    auto fresh = engine.createReadonlyTransaction();
    auto checked = co_await cache->list(*fresh, parent, "", 3);
    CO_ASSERT_OK(checked);
    EXPECT_EQ(test::namesOf(*checked), (std::vector<String>{"a", "b", "c"}));
    EXPECT_FALSE(cache->auditFused());
    CollectedSamples samples;
    EXPECT_EQ(samples.audited("list"), 1);
  }());
}

TEST_F(TestMetaCacheAudit, ConcurrentListUpdateAndRangeErrorsDoNotReportMismatch) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto parent = listParent();
    writeEntry(parent, "a");
    auto fill = engine.createReadonlyTransaction();
    CO_ASSERT_TRUE(co_await cache->list(*fill, parent, "", 3));
    reads.rangeError = true;
    auto fresh = reader();
    CO_ASSERT_TRUE(co_await cache->list(*fresh, parent, "", 3));
    EXPECT_FALSE(cache->auditFused());
    reads.rangeError = false;
    directory.afterRead = [&] {
      writeEntry(parent, "b");
      publishList(parent);
    };
    CO_ASSERT_TRUE(co_await cache->list(*fresh, parent, "", 3));
    EXPECT_FALSE(cache->auditFused());
    CollectedSamples samples;
    // The failed range read and the concurrent update.
    EXPECT_EQ(samples.audited("list"), 2);
    auto latest = engine.createReadonlyTransaction();
    auto after = co_await cache->list(*latest, parent, "", 3);
    CO_ASSERT_OK(after);
    EXPECT_EQ(test::namesOf(*after), (std::vector<String>{"a", "b"}));
    EXPECT_FALSE(cache->auditFused());
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
