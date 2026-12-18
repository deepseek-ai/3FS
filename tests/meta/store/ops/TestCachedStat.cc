#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/io/async/Request.h>
#include <gtest/gtest.h>
#include <linux/limits.h>

#include "common/utils/FaultInjection.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta/store/ops/CachedOpTestBase.h"

namespace hf3fs::meta::server {
namespace {

using meta_cache_directory::Layout;

// Deterministic validation counts: MetaCache's built-in audit sample rate is 0.
template <typename KV>
class TestCachedStat : public CachedOpTestBase<KV> {
 protected:
  // Serves the same stat twice; the second one validates a hit instead of
  // reading FDB when the cache is in use.
  CoTryTask<Inode> statTwice(MetaOperator &meta, const PathAt &at, size_t expectedValidations) {
    this->expectFinished();
    auto first = co_await meta.stat({SUPER_USER, at, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_RETURN_ON_ERROR(first);
    const auto reads = this->directory_.reads.load();
    auto second = co_await meta.stat({SUPER_USER, at, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_RETURN_ON_ERROR(second);
    EXPECT_EQ(this->directory_.reads - reads, expectedValidations);
    EXPECT_EQ(first->stat, second->stat);
    co_return second->stat;
  }
};

TYPED_TEST_SUITE(TestCachedStat, CachedOpTestTypes);

TYPED_TEST(TestCachedStat, WritesAreVisibleThroughTheCache) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    const auto id = created->stat.id;

    // By id: one validation per hit. By name: entry and inode by default.
    auto byId = co_await this->statTwice(meta, PathAt(id), 1);
    CO_ASSERT_OK(byId);
    EXPECT_EQ(byId->acl.perm, p644);
    auto byName = co_await this->statTwice(meta, PathAt(InodeId::root(), "file"), 2);
    CO_ASSERT_OK(byName);
    EXPECT_EQ(byName->id, id);

    // A local write registers, invalidates and refreshes the changed point:
    // the next stat sees the new permission with no stale verdict involved.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(id), AtFlags(), std::nullopt, std::nullopt, p755)));
    auto changed = co_await meta.stat({SUPER_USER, id, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(changed);
    EXPECT_EQ(changed->stat.acl.perm, p755);
    auto again = co_await this->statTwice(meta, PathAt(id), 1);
    CO_ASSERT_OK(again);
    EXPECT_EQ(again->acl.perm, p755);

    // A write that bypassed the local erase (another process) is caught by the
    // directory: publish a newer version for the inode's bucket.
    auto foreign = this->kvEngine()->createReadWriteTransaction();  // the plain engine: untracked
    auto inode = Inode::newFile(id, rootp700, byId->asFile().layout, UtcClock::now());
    CO_ASSERT_OK(co_await foreign->set(Inode::packKey(id), serde::serialize(inode.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    const auto bucket = meta_cache_directory::Dependency::point(Inode::packKey(id)).bucket();
    this->directory_.publish(bucket, uint64_t(foreign->getCommittedVersion()));
    auto foreignStat = co_await meta.stat({SUPER_USER, id, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(foreignStat);
    EXPECT_EQ(foreignStat->stat.acl.perm, p700);
  }());
}

TYPED_TEST(TestCachedStat, OperationNameIsShapeAndTagIsCacheOutcome) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    auto file = co_await meta.create({SUPER_USER, PathAt(dir->stat.id, "file"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    const auto dirId = dir->stat.id;
    const auto fileId = file->stat.id;
    const auto flags = AtFlags(AT_SYMLINK_NOFOLLOW);
    // The three request shapes: inode (getattr), one entry (lookup), full path.
    auto statShapes = [&]() -> CoTask<void> {
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, fileId, flags}));
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(dirId, "file"), flags}));
      CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "dir/file", flags}));
    };

    // Cached phase first: the fixture leaves the cache readable, while disabling
    // it below takes effect immediately and needs no version-floor refresh.
    // Start cold: the setup above already filled what it committed and read.
    const std::array<String, 3> filled{Inode::packKey(dirId), Inode::packKey(fileId), DirEntry::packKey(dirId, "file")};
    this->stack_.metaCache->erase(filled);
    CollectedSamples{};
    for (int round = 0; round < 2; ++round) {
      // The first round fills the cache; the second answers every read from it.
      co_await statShapes();
    }
    // Following the last symlink forces the ordinary resolution: the cached
    // implementation was entered but no cache read could answer the request.
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, PathAt(dirId, "file"), AtFlags(AT_SYMLINK_FOLLOW)}));
    const CollectedSamples cached;
    constexpr std::string_view total = "meta_server.op_total";
    EXPECT_EQ(cached.sumInstance(total, "stat_getattr", "hit"), 1);
    EXPECT_EQ(cached.sumInstance(total, "stat_getattr", "miss"), 1);
    EXPECT_EQ(cached.sumInstance(total, "stat_lookup", "hit"), 1);
    EXPECT_EQ(cached.sumInstance(total, "stat_lookup", "miss"), 2);
    // A full path is never answerable from the cache and reports no outcome.
    EXPECT_EQ(cached.sumInstance(total, "stat_path", ""), 2);
    // The outcome is not part of the in-flight gauge, so it returns to zero.
    EXPECT_EQ(cached.sumInstance("meta_server.op_running", "stat_lookup", ""), 0);

    this->config_.mock_meta().meta_cache().set_enable_read(false);
    CollectedSamples{};
    co_await statShapes();
    const CollectedSamples uncached;
    for (auto instance : {"stat_getattr", "stat_lookup", "stat_path"}) {
      EXPECT_EQ(uncached.sumInstance(total, instance), 1) << instance;
      EXPECT_EQ(uncached.sumInstance(total, instance, ""), 1) << instance;
    }
  }());
}

TYPED_TEST(TestCachedStat, RejectedNameIsNotAHit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    CollectedSamples{};
    // An ordinary parent needs no access read, so the name is rejected before
    // any cache read; the error is not a local answer.
    auto stat = co_await meta.stat(
        {SUPER_USER, PathAt(dir->stat.id, std::string(NAME_MAX + 1, 'a')), AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_ERROR(stat, MetaCode::kNameTooLong);
    const CollectedSamples samples;
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_lookup", "miss"), 1);
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_lookup", "hit"), 0);
  }());
}

TYPED_TEST(TestCachedStat, ParentCheckCanBeEnabledAtRuntime) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    EXPECT_FALSE(this->config_.mock_meta().stat_check_parent());
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "toggle", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(InodeId::root(), "toggle"), 2));
    this->config_.mock_meta().set_stat_check_parent(true);
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(InodeId::root(), "toggle"), 3));
    this->config_.mock_meta().set_stat_check_parent(false);
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(InodeId::root(), "toggle"), 2));
  }());
}

TYPED_TEST(TestCachedStat, ParentCheckOnlyAffectsSingleNameCachedStat) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto parent = co_await meta.mkdirs({SUPER_USER, "private", p700, false});
    CO_ASSERT_OK(parent);
    auto created = co_await meta.create({SUPER_USER, "private/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    auto link = co_await meta.symlink({SUPER_USER, "private/link", "file"});
    CO_ASSERT_OK(link);
    const PathAt fileAt(parent->stat.id, "file"), linkAt(parent->stat.id, "link");
    CO_ASSERT_OK(co_await this->statTwice(meta, fileAt, 2));
    CO_ASSERT_OK(co_await this->statTwice(meta, linkAt, 2));
    const flat::UserInfo other{Uid(1234), Gid(1234), String()};
    const std::vector<PathAt> slowPaths{PathAt(InodeId::root(), "private/file"),
                                        PathAt(InodeId::root(), "private/link"),
                                        PathAt(parent->stat.id, "./file"),
                                        PathAt(parent->stat.id, ".")};
    for (bool cached : {false, true}) {
      this->config_.mock_meta().meta_cache().set_enable_read(cached);
      for (bool checkParent : {false, true, false}) {
        this->config_.mock_meta().set_stat_check_parent(checkParent);
        SCOPED_TRACE(fmt::format("cached={}, checkParent={}", cached, checkParent));
        for (auto flags : {AtFlags(AT_SYMLINK_FOLLOW), AtFlags(AT_SYMLINK_NOFOLLOW)}) {
          for (const auto &path : {fileAt, linkAt}) {
            auto result = co_await meta.stat({other, path, flags});
            if (cached && !checkParent && !flags.followLastSymlink()) {
              CO_ASSERT_OK(result);
              EXPECT_EQ(result->stat.id, path == fileAt ? created->stat.id : link->stat.id);
            } else {
              CO_ASSERT_ERROR(result, MetaCode::kNoPermission);
            }
          }
          auto missing = co_await meta.stat({other, PathAt(parent->stat.id, "missing"), flags});
          if (cached && !checkParent && !flags.followLastSymlink()) {
            CO_ASSERT_ERROR(missing, MetaCode::kNotFound);
          } else {
            CO_ASSERT_ERROR(missing, MetaCode::kNoPermission);
          }
          for (const auto &path : slowPaths)
            CO_ASSERT_ERROR(co_await meta.stat({other, path, flags}), MetaCode::kNoPermission);

          auto paths = slowPaths;
          paths.push_back(fileAt);
          paths.push_back(linkAt);
          auto batch = co_await meta.batchStatByPath({other, paths, flags});
          CO_ASSERT_OK(batch);
          CO_ASSERT_EQ(batch->inodes.size(), paths.size());
          for (const auto &result : batch->inodes) CO_ASSERT_ERROR(result, MetaCode::kNoPermission);
        }
      }
    }
    CO_ASSERT_ERROR(co_await meta.create({other, PathAt(parent->stat.id, "denied"), {}, O_RDONLY, p644}),
                    MetaCode::kNoPermission);
  }());
}

TYPED_TEST(TestCachedStat, SingleNameLookupStillRejectsNonDirectoryParents) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto link = co_await meta.symlink({SUPER_USER, "link", "dir"});
    CO_ASSERT_OK(link);
    this->expectFinished();
    for (bool cached : {false, true}) {
      this->config_.mock_meta().meta_cache().set_enable_read(cached);
      for (bool checkParent : {false, true}) {
        this->config_.mock_meta().set_stat_check_parent(checkParent);
        for (auto parent : {file->stat.id, link->stat.id}) {
          SCOPED_TRACE(fmt::format("cached={}, checkParent={}, parent={}", cached, checkParent, parent));
          for (auto flags : {AtFlags(AT_SYMLINK_NOFOLLOW), AtFlags(AT_SYMLINK_FOLLOW)}) {
            // Repeat after the negative dentry has been cached too.
            for (int repeat = 0; repeat < 2; ++repeat)
              CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, PathAt(parent, "child"), flags}),
                              MetaCode::kNotDirectory);
          }
        }
      }
    }
  }());
}

TYPED_TEST(TestCachedStat, RemovedNamesAndNegativeEntries) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    // A missing name is a cached absence; creating it invalidates the absence.
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "missing", AtFlags(AT_SYMLINK_NOFOLLOW)}), MetaCode::kNotFound);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "missing", AtFlags(AT_SYMLINK_NOFOLLOW)}), MetaCode::kNotFound);
    auto created = co_await meta.create({SUPER_USER, "missing", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    auto found = co_await this->statTwice(meta, PathAt(InodeId::root(), "missing"), 2);
    CO_ASSERT_OK(found);
    EXPECT_EQ(found->id, created->stat.id);

    // Removing the name: the cached entry and inode are gone with the commit,
    // and a lookup is a plain kNotFound, never an inconsistency.
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "missing", AtFlags(), false}));
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "missing", AtFlags(AT_SYMLINK_NOFOLLOW)}), MetaCode::kNotFound);
    // By id the unlinked inode is still visible until GC (allow_stat_deleted_inodes
    // defaults to true); the cached answer must agree with the uncached one.
    auto unlinked = co_await this->statTwice(meta, PathAt(created->stat.id), 1);
    CO_ASSERT_OK(unlinked);
    EXPECT_EQ(unlinked->nlink, 0);
    this->config_.mock_meta().set_allow_stat_deleted_inodes(false);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, created->stat.id, AtFlags(AT_SYMLINK_NOFOLLOW)}),
                    MetaCode::kNotFound);

    // Directories and multi-component paths keep working through the slow path.
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "a/b", p755, true}));
    auto deep = co_await this->statTwice(meta, PathAt(InodeId::root(), "a/b"), 0);
    CO_ASSERT_OK(deep);
    EXPECT_TRUE(deep->isDirectory());
  }());
}

TYPED_TEST(TestCachedStat, ReadSwitchAndDrainFallBackToFdb) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    const auto id = created->stat.id;
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(id), 1));
    EXPECT_GT(this->stack_.metaCache->bytes(), 0);

    // Hot switch off: no validation and no new cache entries, writes still
    // register (the write set must stay covered whatever the read side does).
    this->config_.mock_meta().meta_cache().set_enable_read(false);
    // MockMeta has no MetaServer config callback/refresh worker. Apply the
    // same admission gate and re-enable barrier explicitly in this fixture.
    this->stack_.metaCache->setReadEnabled(false);
    const auto bytes = this->stack_.metaCache->bytes();
    auto other = co_await meta.create({SUPER_USER, "other", {}, O_RDONLY, p644});
    CO_ASSERT_OK(other);
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(other->stat.id), 0));
    EXPECT_EQ(this->stack_.metaCache->bytes(), bytes);
    EXPECT_GT(this->directory_.beginCalls, 0);
    this->config_.mock_meta().meta_cache().set_enable_read(true);
    this->stack_.metaCache->setReadEnabled(true);
    CO_ASSERT_OK(co_await this->stack_.metaCache->refreshReadVersion());
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(other->stat.id), 1));

    // Every shard drained: permits stop, hits are refused and nothing new is
    // cached, while stats keep being served from FDB.
    for (uint32_t shard = 0; shard < Layout::shardCount(); ++shard)
      CO_ASSERT_OK(co_await this->stack_.store->drain(this->directory_.descriptorOf(shard)));
    CO_ASSERT_OK(co_await this->stack_.view->refresh());
    auto third = co_await meta.create({SUPER_USER, "third", {}, O_RDONLY, p644});
    CO_ASSERT_OK(third);
    const auto reads = this->directory_.reads.load();
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(third->stat.id), 0));
    CO_ASSERT_OK(co_await this->statTwice(meta, PathAt(id), 0));
    EXPECT_EQ(this->directory_.reads, reads);
  }());
}

TYPED_TEST(TestCachedStat, NameLengthAndBatchMetricsMatchUncachedReads) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "metrics", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    for (bool cached : {false, true, true}) {
      this->config_.mock_meta().meta_cache().set_enable_read(cached);
      CO_ASSERT_ERROR(
          co_await meta.stat(
              {SUPER_USER, PathAt(InodeId::root(), String(NAME_MAX + 1, 'a')), AtFlags(AT_SYMLINK_NOFOLLOW)}),
          MetaCode::kNameTooLong);
      CollectedSamples{};  // drain what the preceding stat recorded
      auto stats = co_await meta.batchStat(
          BatchStatReq(SUPER_USER, {InodeId::root(), created->stat.id, created->stat.id, InodeId(UINT64_MAX)}));
      CO_ASSERT_OK(stats);
      EXPECT_EQ(stats->inodes.size(), 4);
      const CollectedSamples samples;
      EXPECT_EQ(samples.sum("meta_server.batch_stat_items"), 4);
      EXPECT_EQ(samples.sum("meta_server.batch_stat_file"), 2);
      EXPECT_EQ(samples.sum("meta_server.batch_stat_dir"), 1);
      EXPECT_EQ(samples.sum("meta_server.batch_stat_missing"), 1);
    }
  }());
}

TYPED_TEST(TestCachedStat, NoOutcomeWithoutAnAttempt) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    // The deadline passes before the driver's first attempt.
    this->config_.mock_meta().set_operation_timeout(1_ns);
    CollectedSamples{};
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, file->stat.id, AtFlags(AT_SYMLINK_NOFOLLOW)}),
                    MetaCode::kOperationTimeout);
    const CollectedSamples samples;
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_getattr"), 1);
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_getattr", ""), 1);
  }());
}

class TestCachedStatRetry : public CachedOpTestBase<kv::mem::MemKV> {};

TEST_F(TestCachedStatRetry, MissSurvivesRetryAfterConcurrentFill) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createCluster();
    auto &meta = cluster.meta().getOperator();
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    expectFinished();
    // Start cold: create already filled the inode it committed.
    erase(file->stat.id);
    const StatReq req{SUPER_USER, file->stat.id, AtFlags(AT_SYMLINK_NOFOLLOW)};
    CollectedSamples{};

    // The first FDB read of `retried` fails retryably after a delay. `filler`
    // runs meanwhile without fault injection and fills the cache, so the retry
    // answers every read locally.
    auto retried = [&]() -> CoTryTask<StatRsp> {
      FAULT_INJECTION_SET(100, 1);
      co_return co_await meta.stat(req);
    };
    auto filler = [&]() -> CoTryTask<StatRsp> {
      folly::RequestContextScopeGuard clean;
      co_await folly::coro::sleep(std::chrono::milliseconds(1));
      co_return co_await meta.stat(req);
    };
    auto [first, second] = co_await folly::coro::collectAll(retried(), filler());
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(second);
    const CollectedSamples raced;
    EXPECT_EQ(raced.sumInstance("meta_server.op_total", "stat_getattr", "miss"), 2);
    EXPECT_EQ(raced.sumInstance("meta_server.op_total", "stat_getattr", "hit"), 0);

    // The cache was filled: a later request is a hit.
    CO_ASSERT_OK(co_await meta.stat(req));
    const CollectedSamples later;
    EXPECT_EQ(later.sumInstance("meta_server.op_total", "stat_getattr", "hit"), 1);
  }());
}

class TestCachedStatAudit : public CachedOpTestBase<kv::mem::MemKV> {
 protected:
  // These tests corrupt the cache on purpose: the mismatch is expected.
  MetaCache::ExpectAuditMismatch expectMismatch_;
};

TEST_F(TestCachedStatAudit, InodeMismatchRetriesTheLookupFromFdb) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createCluster();
    auto &meta = cluster.meta().getOperator();
    auto original = co_await meta.create({SUPER_USER, "target", {}, O_RDONLY, p644});
    auto replacement = co_await meta.create({SUPER_USER, "replacement", {}, O_RDONLY, p644});
    CO_ASSERT_OK(original);
    CO_ASSERT_OK(replacement);
    expectFinished();
    const PathAt at(InodeId::root(), "target");
    auto warmed = co_await meta.stat({SUPER_USER, at, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(warmed);
    EXPECT_EQ(warmed->stat.id, original->stat.id);

    // Simulate an external writer that retargeted the name and changed the
    // original inode without registering either mutation with the directory.
    auto foreign = kvEngine()->createReadWriteTransaction();
    const auto retargeted = DirEntry::newFile(InodeId::root(), "target", replacement->stat.id);
    Inode changed(original->stat);
    changed.nlink = 2;
    CO_ASSERT_OK(co_await foreign->set(retargeted.packKey(), serde::serialize(retargeted.data())));
    CO_ASSERT_OK(co_await foreign->set(changed.packKey(), serde::serialize(changed.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    auditAtInode(changed.id);
    CollectedSamples discard;

    auto checked = co_await meta.stat({SUPER_USER, at, AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(checked);
    EXPECT_TRUE(stack_.metaCache->auditFused());
    // The mismatch fails the attempt, and the retry resolves the name on FDB
    // rather than through the unsampled cached entry.
    EXPECT_EQ(checked->stat.id, replacement->stat.id);
    const CollectedSamples samples;
    EXPECT_EQ(samples.audited("dentry"), 0);
    EXPECT_EQ(samples.audited("inode"), 1);
    // A failed cache read is a miss.
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_lookup", "miss"), 1);
    EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_lookup", "hit"), 0);
    EXPECT_EQ(samples.sum("meta_server.stat_file"), 1);
  }());
}

template <typename KV>
class TestStatWithoutCacheDirectory : public MetaTestBase<KV> {};

TYPED_TEST_SUITE(TestStatWithoutCacheDirectory, CachedOpTestTypes);

TYPED_TEST(TestStatWithoutCacheDirectory, CachedStatFallsBackToFdbAndPreservesPathChecks) {
  MockCluster::Config config;
  config.mock_meta().meta_cache().set_enable_read(true);
  config.mock_meta().set_acl_cache_time(0_s);
  meta_cache_directory::test::AllShardsDirectory directory;
  CacheStack stack;
  SCOPE_EXIT { stack.stop(); };
  ASSERT_OK(stack.start(*this->kvEngine(), directory, {}, 3, "cached_stat_bypass"));
  auto cacheAware = std::make_shared<CacheAwareKVEngine>(this->kvEngine(), *stack.writer, *stack.metaCache);
  auto cluster = MockCluster::create(cacheAware, config, stack.metaCache);
  auto &meta = cluster.meta().getOperator();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto file = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    auto parent = co_await meta.mkdirs({SUPER_USER, "private", p700, false});
    CO_ASSERT_OK(parent);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "private/file", {}, O_RDONLY, p644}));
    const flat::UserInfo other{Uid(1234), Gid(1234), String()};
    for (bool checkParent : {false, true}) {
      config.mock_meta().set_stat_check_parent(checkParent);
      for (int repeat = 0; repeat < 2; ++repeat) {
        auto byName = co_await meta.stat({SUPER_USER, "file", AtFlags(AT_SYMLINK_NOFOLLOW)});
        CO_ASSERT_OK(byName);
        EXPECT_EQ(byName->stat.id, file->stat.id);
        auto byId = co_await meta.stat({SUPER_USER, file->stat.id, AtFlags(AT_SYMLINK_NOFOLLOW)});
        CO_ASSERT_OK(byId);
        EXPECT_EQ(byId->stat.id, file->stat.id);
        CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "missing", AtFlags(AT_SYMLINK_NOFOLLOW)}), MetaCode::kNotFound);
        CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, PathAt(file->stat.id, "child"), AtFlags()}),
                        MetaCode::kNotDirectory);
        CO_ASSERT_ERROR(co_await meta.stat({other, "private/file", AtFlags(AT_SYMLINK_NOFOLLOW)}),
                        MetaCode::kNoPermission);
      }
      auto batch = co_await meta.batchStatByPath({other, {PathAt(parent->stat.id, "file")}, AtFlags()});
      CO_ASSERT_OK(batch);
      CO_ASSERT_EQ(batch->inodes.size(), 1);
      CO_ASSERT_ERROR(batch->inodes[0], MetaCode::kNoPermission);
    }

    EXPECT_EQ(directory.beginCalls, 0);
    EXPECT_EQ(directory.finishCalls, 0);
    EXPECT_EQ(directory.reads, 0);
    EXPECT_EQ(stack.metaCache->bytes(), 0);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
