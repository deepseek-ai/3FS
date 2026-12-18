#include <algorithm>
#include <fmt/format.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/ListTestHelpers.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta/store/ops/CachedOpTestBase.h"

namespace hf3fs::meta::server {
namespace {

using meta_cache_directory::Layout;

template <typename KV>
class TestCachedList : public CachedOpTestBase<KV> {
 protected:
  // Lists `dir` completely by id in pages of `limit`, as the FUSE client does.
  CoTryTask<ListRsp> listAll(MetaOperator &meta, InodeId dir, int32_t limit, bool status) {
    co_return co_await test::listAll(
        [&](const String &prev) { return meta.list(ListReq(SUPER_USER, dir, prev, limit, status)); });
  }

  static std::vector<std::string> orderedNames(std::string_view prefix, size_t count) {
    std::vector<std::string> result;
    for (size_t index = 0; index < count; ++index) result.push_back(fmt::format("{}{:02}", prefix, index));
    return result;
  }
};

TYPED_TEST_SUITE(TestCachedList, CachedOpTestTypes);

TYPED_TEST(TestCachedList, RangesAreSharedAcrossCursorsAndLimitsAndInvalidatedByParentWrites) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    const auto id = dir->stat.id;
    auto expected = this->orderedNames("file-", 8);
    for (const auto &name : expected)
      CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/" + name, {}, O_RDONLY, p644}));

    // Successful commits finish in the foreground, so warm-up can populate
    // the cache without encountering their former LOCKED words.
    this->expectFinished();
    // The first pass caches the directory in blocks of at most kPageSize.
    // The second validates the directory inode and all blocks in two reads.
    auto first = co_await this->listAll(meta, id, 100, false);
    CO_ASSERT_OK(first);
    EXPECT_EQ(test::namesOf(*first), expected);
    const auto bytes = this->stack_.metaCache->listBytes();
    EXPECT_GT(bytes, 0);
    auto reads = this->directory_.reads.load();
    CollectedSamples{};
    auto second = co_await this->listAll(meta, id, 100, false);
    CO_ASSERT_OK(second);
    EXPECT_EQ(test::namesOf(*second), expected);
    EXPECT_EQ(this->directory_.reads - reads, 2);
    {
      // One page served from three blocks is one lookup, as is the directory
      // inode; the whole request is a hit.
      const CollectedSamples samples;
      EXPECT_EQ(samples.sumInstance("meta_cache.list_access", "list", "hit"), 1);
      EXPECT_EQ(samples.sum("meta_cache.list_access"), 1);
      EXPECT_EQ(samples.sumInstance("meta_cache.inode_access", "list", "hit"), 1);
      EXPECT_EQ(samples.sumInstance("meta_server.op_total", "list", "hit"), 1);
      EXPECT_EQ(samples.sumInstance("meta_server.op_total", "list", "miss"), 0);
    }
    // Cursor and limit changes reuse the same blocks. A lapsed read permit
    // may drop a block without restoring it, so equality depends on timing.
    EXPECT_LE(this->stack_.metaCache->listBytes(), bytes);

    // Limit hints round up to whole three-entry blocks: limits two and
    // three both take three pages, while five takes two pages.
    reads = this->directory_.reads.load();
    auto byTwo = co_await this->listAll(meta, id, 2, false);
    CO_ASSERT_OK(byTwo);
    EXPECT_EQ(test::namesOf(*byTwo), expected);
    EXPECT_EQ(this->directory_.reads - reads, 3 * 2);
    reads = this->directory_.reads.load();
    auto byThree = co_await this->listAll(meta, id, 3, false);
    CO_ASSERT_OK(byThree);
    EXPECT_EQ(test::namesOf(*byThree), expected);
    EXPECT_EQ(this->directory_.reads - reads, 3 * 2);
    reads = this->directory_.reads.load();
    auto byFive = co_await this->listAll(meta, id, 5, false);
    CO_ASSERT_OK(byFive);
    EXPECT_EQ(test::namesOf(*byFive), expected);
    EXPECT_EQ(this->directory_.reads - reads, 2 * 2);
    EXPECT_LE(this->stack_.metaCache->listBytes(), bytes);

    // Arbitrary existing and missing cursors share those blocks as well.
    // Include both ends explicitly, then use a fixed seed for varied slices.
    std::vector<std::string> cursors{"", expected.front(), expected.front() + "-gap", expected.back(), "z"};
    std::mt19937 random(0x4c495354);
    for (size_t index = 0; index < 12; ++index) {
      auto cursor = expected[random() % expected.size()];
      if (index % 2) cursor += "-gap";
      cursors.push_back(std::move(cursor));
    }
    reads = this->directory_.reads.load();
    for (const auto &cursor : cursors) {
      const int32_t limit = 1 + random() % 11;
      const auto first = std::upper_bound(expected.begin(), expected.end(), cursor);
      const auto count = std::min<size_t>(DirEntryList::alignLimit(limit, this->kPageSize), expected.end() - first);
      const std::vector<std::string> slice(first, first + count);
      auto page = co_await meta.list(ListReq(SUPER_USER, id, cursor, limit, false));
      CO_ASSERT_OK(page);
      EXPECT_EQ(test::namesOf(*page), slice) << "prev=" << cursor << ", limit=" << limit;
      EXPECT_EQ(page->more, first + count != expected.end()) << "prev=" << cursor << ", limit=" << limit;
    }
    EXPECT_EQ(this->directory_.reads - reads, cursors.size() * 2);
    EXPECT_LE(this->stack_.metaCache->listBytes(), bytes);

    // A local create registers the parent prefix; every range of the directory
    // is reloaded and the listing shows the new name, whether the writer has
    // finished (newer version) or not yet (LOCKED).
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/file-08", {}, O_RDONLY, p644}));
    expected.push_back("file-08");
    auto grown = co_await this->listAll(meta, id, 2, false);
    CO_ASSERT_OK(grown);
    EXPECT_EQ(test::namesOf(*grown), expected);

    // A remove the same way.
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir/" + expected.front(), AtFlags(), false}));
    expected.erase(expected.begin());
    auto shrunk = co_await this->listAll(meta, id, 4, false);
    CO_ASSERT_OK(shrunk);
    EXPECT_EQ(test::namesOf(*shrunk), expected);
    auto shrunkAgain = co_await this->listAll(meta, id, 100, false);
    CO_ASSERT_OK(shrunkAgain);
    EXPECT_EQ(test::namesOf(*shrunkAgain), expected);

    // A write that bypassed the local engine (another process) is caught by
    // the directory word of the parent prefix. Until the word moves, the cached
    // ranges are served as they are. Rewarm after every pending write has
    // finished, so this assertion never depends on a cached LOCKED result.
    this->expectFinished();
    auto warmed = co_await this->listAll(meta, id, 100, false);
    CO_ASSERT_OK(warmed);
    EXPECT_EQ(test::namesOf(*warmed), expected);
    auto foreign = this->kvEngine()->createReadWriteTransaction();  // the plain engine: untracked
    const auto entry = DirEntry::newFile(id, "foreign", InodeId(0x7fff0001));
    CO_ASSERT_OK(co_await foreign->set(entry.packKey(), serde::serialize(entry.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    auto before = co_await this->listAll(meta, id, 4, false);
    CO_ASSERT_OK(before);
    EXPECT_EQ(test::namesOf(*before), expected);
    this->directory_.publish(MetaKeyPolicy::listing(id).bucket(), uint64_t(foreign->getCommittedVersion()));
    auto after = co_await this->listAll(meta, id, 4, false);
    CO_ASSERT_OK(after);
    expected.push_back("foreign");  // "file-..." < "foreign"
    EXPECT_EQ(test::namesOf(*after), expected);
  }());
}

TYPED_TEST(TestCachedList, StatusComesFromTheInodeCacheAndFallsBackWhenItDisagrees) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    const auto id = dir->stat.id;
    std::vector<InodeId> files;
    for (int i = 0; i < 3; ++i) {
      auto created = co_await meta.create({SUPER_USER, fmt::format("dir/file-{}", i), {}, O_RDONLY, p644});
      CO_ASSERT_OK(created);
      files.push_back(created->stat.id);
    }

    this->expectFinished();
    // With status: the ranges plus every inode, all validated on the second pass
    // (one read for the directory inode, one for the page, and one per shard
    // the inodes fall into).
    auto first = co_await this->listAll(meta, id, 10, true);
    CO_ASSERT_OK(first);
    CO_ASSERT_EQ(first->inodes.size(), 3);
    std::set<uint32_t> shards;
    for (auto file : files)
      shards.insert(Layout::shardFor(meta_cache_directory::Dependency::point(Inode::packKey(file)).bucket()));
    const auto reads = this->directory_.reads.load();
    auto second = co_await this->listAll(meta, id, 10, true);
    CO_ASSERT_OK(second);
    EXPECT_EQ(this->directory_.reads - reads, 2 + shards.size());
    EXPECT_EQ(first->inodes, second->inodes);

    // A permission change is a local inode write: the next listing shows it.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(files[1]), AtFlags(), std::nullopt, std::nullopt, p700)));
    auto changed = co_await this->listAll(meta, id, 10, true);
    CO_ASSERT_OK(changed);
    CO_ASSERT_EQ(changed->inodes.size(), 3);
    EXPECT_EQ(changed->inodes[1].acl.perm, p700);

    // An entry whose inode the cache does not see (a foreign write of the
    // entry alone): the page is answered from FDB instead, where the usual
    // inconsistency diagnostics apply.
    auto foreign = this->kvEngine()->createReadWriteTransaction();
    const auto dangling = DirEntry::newFile(id, "dangling", InodeId(0x7fff0002));
    CO_ASSERT_OK(co_await foreign->set(dangling.packKey(), serde::serialize(dangling.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    this->directory_.publish(MetaKeyPolicy::listing(id).bucket(), uint64_t(foreign->getCommittedVersion()));
    CO_ASSERT_ERROR(co_await this->listAll(meta, id, 10, true), MetaCode::kInconsistent);
    CO_ASSERT_ERROR(co_await this->listAll(meta, id, 10, true), MetaCode::kInconsistent);
    // Without status the page itself is fine and lists the dangling name.
    auto plain = co_await this->listAll(meta, id, 10, false);
    CO_ASSERT_OK(plain);
    EXPECT_EQ(plain->entries.size(), 4);
  }());
}

TYPED_TEST(TestCachedList, DirectoryByIdFollowsTheUncachedRules) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    auto file = co_await meta.create({SUPER_USER, "dir/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);

    CO_ASSERT_ERROR(co_await meta.list(ListReq(SUPER_USER, file->stat.id)), MetaCode::kNotDirectory);
    CO_ASSERT_ERROR(co_await meta.list(ListReq(SUPER_USER, InodeId(0x7fff0003))), MetaCode::kNotFound);
    // A path is still resolved the ordinary way.
    auto byPath = co_await meta.list(ListReq(SUPER_USER, Path("dir")));
    CO_ASSERT_OK(byPath);
    EXPECT_EQ(byPath->entries.size(), 1);

    // A removed directory addressed by its id is gone, cached inode or not.
    CO_ASSERT_OK(co_await this->listAll(meta, dir->stat.id, 10, false));
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));
    CO_ASSERT_ERROR(co_await meta.list(ListReq(SUPER_USER, dir->stat.id)), MetaCode::kNotFound);
  }());
}

TYPED_TEST(TestCachedList, ReadSwitchFallsBackToTheUncachedOp) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "dir/file", {}, O_RDONLY, p644}));

    this->expectFinished();
    // Cached reads off: the whole list op runs uncached, nothing is cached or validated.
    this->config_.mock_meta().meta_cache().set_enable_read(false);
    CO_ASSERT_OK(co_await this->listAll(meta, dir->stat.id, 10, false));
    EXPECT_EQ(this->stack_.metaCache->listBytes(), 0);
    const auto reads = this->directory_.reads.load();
    CO_ASSERT_OK(co_await this->listAll(meta, dir->stat.id, 10, false));
    EXPECT_EQ(this->directory_.reads - reads, 0);
    EXPECT_EQ(this->stack_.metaCache->listBytes(), 0);

    this->config_.mock_meta().meta_cache().set_enable_read(true);
    CO_ASSERT_OK(co_await this->listAll(meta, dir->stat.id, 10, false));
    EXPECT_GT(this->stack_.metaCache->listBytes(), 0);
    const auto cachedReads = this->directory_.reads.load();
    CO_ASSERT_OK(co_await this->listAll(meta, dir->stat.id, 10, false));
    EXPECT_EQ(this->directory_.reads - cachedReads, 2);  // directory inode and list ranges
  }());
}

TYPED_TEST(TestCachedList, NonpositiveDefaultLimitMatchesUncachedReads) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "entry", {}, O_RDONLY, p644}));
    for (int32_t limit : {0, -1}) {
      this->config_.mock_meta().set_list_default_limit(limit);
      this->config_.mock_meta().meta_cache().set_enable_read(false);
      auto uncached = co_await meta.list(ListReq(SUPER_USER, InodeId::root()));
      CO_ASSERT_OK(uncached);
      this->config_.mock_meta().meta_cache().set_enable_read(true);
      auto cached = co_await meta.list(ListReq(SUPER_USER, InodeId::root()));
      CO_ASSERT_OK(cached);
      EXPECT_EQ(test::namesOf(*cached), test::namesOf(*uncached));
      EXPECT_EQ(cached->more, uncached->more);
    }
  }());
}

class TestCachedListAudit : public CachedOpTestBase<kv::mem::MemKV> {
 protected:
  // These tests corrupt the cache on purpose: the mismatch is expected.
  MetaCache::ExpectAuditMismatch expectMismatch_;
};

TEST_F(TestCachedListAudit, StatusInodeMismatchRetriesThePageFromFdb) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    auto file = co_await meta.create({SUPER_USER, "dir/before", {}, O_RDONLY, p644});
    CO_ASSERT_OK(dir);
    CO_ASSERT_OK(file);
    expectFinished();
    const ListReq request(SUPER_USER, dir->stat.id, "", 3, true);
    auto warmed = co_await meta.list(request);
    CO_ASSERT_OK(warmed);
    EXPECT_EQ(test::namesOf(*warmed), std::vector<String>{"before"});

    auto foreign = kvEngine()->createReadWriteTransaction();
    const auto renamed = DirEntry::newFile(dir->stat.id, "after", file->stat.id);
    Inode changed(file->stat);
    changed.nlink = 2;
    CO_ASSERT_OK(co_await foreign->clear(DirEntry::packKey(dir->stat.id, "before")));
    CO_ASSERT_OK(co_await foreign->set(renamed.packKey(), serde::serialize(renamed.data())));
    CO_ASSERT_OK(co_await foreign->set(changed.packKey(), serde::serialize(changed.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    auditAtInode(changed.id);
    CollectedSamples discard;

    auto checked = co_await meta.list(request);
    CO_ASSERT_OK(checked);
    EXPECT_TRUE(stack_.metaCache->auditFused());
    // The inode keeps its type, so only the retry on FDB drops the stale name.
    EXPECT_EQ(test::namesOf(*checked), std::vector<String>{"after"});
    CO_ASSERT_EQ(checked->inodes.size(), 1);
    EXPECT_EQ(checked->inodes.front().id, changed.id);
    EXPECT_EQ(checked->inodes.front().nlink, 2);
    const CollectedSamples samples;
    EXPECT_EQ(samples.audited("list"), 0);
    EXPECT_EQ(samples.audited("inode"), 1);
  }());
}

TEST_F(TestCachedListAudit, StatusInodeMismatchRetriesTheDirectoryPermissionFromFdb) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    auto file = co_await meta.create({SUPER_USER, "dir/file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(dir);
    CO_ASSERT_OK(file);
    expectFinished();
    const flat::UserInfo other{Uid(1234), Gid(1234), String()};
    const ListReq request(other, dir->stat.id, "", 3, true);
    CO_ASSERT_OK(co_await meta.list(request));

    // The old cached parent grants READ; the backing parent revokes it. Only
    // the child's inode is sampled; the retry rechecks the parent on FDB.
    auto foreign = kvEngine()->createReadWriteTransaction();
    Inode parent(dir->stat);
    parent.acl.perm = p700;
    Inode changed(file->stat);
    changed.nlink = 2;
    CO_ASSERT_OK(co_await foreign->set(parent.packKey(), serde::serialize(parent.data())));
    CO_ASSERT_OK(co_await foreign->set(changed.packKey(), serde::serialize(changed.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    auditAtInode(changed.id);
    CollectedSamples discard;

    CO_ASSERT_ERROR(co_await meta.list(request), MetaCode::kNoPermission);
    EXPECT_TRUE(stack_.metaCache->auditFused());
    const CollectedSamples samples;
    EXPECT_EQ(samples.audited("list"), 0);
    EXPECT_EQ(samples.audited("inode"), 1);
  }());
}

TEST_F(TestCachedListAudit, MismatchAfterAMissingInodeStillRetriesTheOperation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    auto first = co_await meta.create({SUPER_USER, "dir/a", {}, O_RDONLY, p644});
    auto second = co_await meta.create({SUPER_USER, "dir/b", {}, O_RDONLY, p644});
    CO_ASSERT_OK(dir);
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(second);
    expectFinished();
    const flat::UserInfo other{Uid(1234), Gid(1234), String()};
    const ListReq request(other, dir->stat.id, "", 3, true);
    CO_ASSERT_OK(co_await meta.list(request));

    // The first inode is gone from FDB and from the local cache, which would
    // send the page to FDB; the second mismatches its audit. The mismatch must
    // still retry the whole operation, which rechecks the revoked parent.
    auto foreign = kvEngine()->createReadWriteTransaction();
    Inode parent(dir->stat);
    parent.acl.perm = p700;
    Inode changed(second->stat);
    changed.nlink = 2;
    CO_ASSERT_OK(co_await foreign->clear(DirEntry::packKey(dir->stat.id, "a")));
    CO_ASSERT_OK(co_await foreign->clear(Inode::packKey(first->stat.id)));
    CO_ASSERT_OK(co_await foreign->set(parent.packKey(), serde::serialize(parent.data())));
    CO_ASSERT_OK(co_await foreign->set(changed.packKey(), serde::serialize(changed.data())));
    CO_ASSERT_OK(co_await foreign->commit());
    stack_.metaCache->erase(std::vector<String>{Inode::packKey(first->stat.id)});
    auditAtInode(changed.id);
    CollectedSamples discard;

    CO_ASSERT_ERROR(co_await meta.list(request), MetaCode::kNoPermission);
    EXPECT_TRUE(stack_.metaCache->auditFused());
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
