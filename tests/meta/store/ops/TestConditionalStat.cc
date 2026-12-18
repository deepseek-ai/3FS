#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "meta/components/MetaCache.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta/store/ops/CachedOpTestBase.h"

namespace hf3fs::meta::server {
namespace {

// Conditional stat: clients send the versions of the copies they hold, and a
// current copy is answered without the inode, the local LRU or FDB.
template <typename KV>
class TestConditionalStat : public CachedOpTestBase<KV> {
 protected:
  static StatReq getattr(InodeId id, uint64_t version) {
    StatReq req(SUPER_USER, PathAt(id), AtFlags(AT_SYMLINK_NOFOLLOW));
    req.cachedVersion = version;
    return req;
  }
  static StatReq lookup(InodeId parent, std::string name, uint64_t entryVersion, InodeId id, uint64_t version) {
    StatReq req(SUPER_USER, PathAt(parent, std::move(name)), AtFlags(AT_SYMLINK_NOFOLLOW));
    req.cachedEntryVersion = entryVersion;
    req.cachedInodeId = id;
    req.cachedVersion = version;
    return req;
  }
  static int64_t localLookups(const CollectedSamples &samples) {
    return samples.localLookups("inode") + samples.localLookups("dentry");
  }
};

TYPED_TEST_SUITE(TestConditionalStat, CachedOpTestTypes);

TYPED_TEST(TestConditionalStat, Getattr) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    const auto id = created->stat.id;

    auto first = co_await meta.stat(this->getattr(id, 0));
    CO_ASSERT_OK(first);
    EXPECT_NE(first->stat.id, InodeId::unchanged());
    CO_ASSERT_NE(first->version, 0);
    EXPECT_EQ(first->entryVersion, 0);

    // A current copy needs one directory word and nothing local: even with the
    // local entry gone, nothing is loaded.
    this->erase(id);
    CollectedSamples{};
    auto reads = this->directory_.wordsRead.load();
    auto same = co_await meta.stat(this->getattr(id, first->version));
    CO_ASSERT_OK(same);
    EXPECT_EQ(same->stat.id, InodeId::unchanged());
    EXPECT_EQ(same->version, first->version);
    EXPECT_EQ(this->directory_.wordsRead - reads, 1);
    {
      const CollectedSamples samples;
      EXPECT_EQ(this->localLookups(samples), 0);
      EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_getattr", "client"), 1);
    }

    // A local write makes the copy stale; the reply carries the new value.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(id), AtFlags(), std::nullopt, std::nullopt, p755)));
    auto changed = co_await meta.stat(this->getattr(id, first->version));
    CO_ASSERT_OK(changed);
    EXPECT_NE(changed->stat.id, InodeId::unchanged());
    EXPECT_EQ(changed->stat.acl.perm, p755);
    EXPECT_GT(changed->version, first->version);

    // An unlinked inode is never labeled, by stat or batchStat, and a copy
    // from before the unlink is stale: hiding deleted inodes is never skipped.
    auto other = co_await meta.create({SUPER_USER, "other", {}, O_RDONLY, p644});
    CO_ASSERT_OK(other);
    auto live = co_await meta.stat(this->getattr(other->stat.id, 0));
    CO_ASSERT_OK(live);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "other", AtFlags(), false}));
    auto unlinked = co_await meta.stat(this->getattr(other->stat.id, 0));
    CO_ASSERT_OK(unlinked);
    EXPECT_EQ(unlinked->stat.nlink, 0);
    EXPECT_EQ(unlinked->version, 0);
    auto unlinkedBatch = co_await meta.batchStat({SUPER_USER, {other->stat.id}});
    CO_ASSERT_OK(unlinkedBatch);
    EXPECT_EQ(unlinkedBatch->versions, std::vector<uint64_t>{0});
    this->config_.mock_meta().set_allow_stat_deleted_inodes(false);
    CO_ASSERT_ERROR(co_await meta.stat(this->getattr(other->stat.id, live->version)), MetaCode::kNotFound);
    this->config_.mock_meta().set_allow_stat_deleted_inodes(true);

    // Without cached reads the versions are ignored and no reply is labeled.
    this->config_.mock_meta().meta_cache().set_enable_read(false);
    auto plain = co_await meta.stat(this->getattr(id, changed->version));
    CO_ASSERT_OK(plain);
    EXPECT_NE(plain->stat.id, InodeId::unchanged());
    EXPECT_EQ(plain->version, 0);
  }());
}

TYPED_TEST(TestConditionalStat, Lookup) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir", p755, false});
    CO_ASSERT_OK(dir);
    const auto parent = dir->stat.id;
    auto created = co_await meta.create({SUPER_USER, PathAt(parent, "file"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    const auto id = created->stat.id;

    auto first = co_await meta.stat(this->lookup(parent, "file", 0, InodeId(0), 0));
    CO_ASSERT_OK(first);
    EXPECT_NE(first->stat.id, InodeId::unchanged());
    EXPECT_EQ(first->stat.id, id);
    CO_ASSERT_NE(first->version, 0);
    CO_ASSERT_NE(first->entryVersion, 0);

    CollectedSamples{};
    auto reads = this->directory_.wordsRead.load();
    auto same = co_await meta.stat(this->lookup(parent, "file", first->entryVersion, id, first->version));
    CO_ASSERT_OK(same);
    EXPECT_EQ(same->stat.id, InodeId::unchanged());
    EXPECT_EQ(same->version, first->version);
    EXPECT_EQ(same->entryVersion, first->entryVersion);
    EXPECT_EQ(this->directory_.wordsRead - reads, 2);
    {
      const CollectedSamples samples;
      EXPECT_EQ(this->localLookups(samples), 0);
      EXPECT_EQ(samples.sumInstance("meta_server.op_total", "stat_lookup", "client"), 1);
    }

    // Only the inode changed: the entry stays current and is not reloaded.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(id), AtFlags(), std::nullopt, std::nullopt, p755)));
    auto changed = co_await meta.stat(this->lookup(parent, "file", first->entryVersion, id, first->version));
    CO_ASSERT_OK(changed);
    EXPECT_NE(changed->stat.id, InodeId::unchanged());
    EXPECT_EQ(changed->stat.acl.perm, p755);
    EXPECT_EQ(changed->entryVersion, first->entryVersion);
    EXPECT_GT(changed->version, first->version);

    // Only the entry changed: the inode copy is current but answers nothing
    // without its entry, so neither copy counts as a client lookup.
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt(parent, "file"), PathAt(parent, "moved")}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, PathAt(parent, "moved"), PathAt(parent, "file")}));
    CollectedSamples{};
    auto moved = co_await meta.stat(this->lookup(parent, "file", changed->entryVersion, id, changed->version));
    CO_ASSERT_OK(moved);
    EXPECT_EQ(moved->stat.id, id);
    EXPECT_GT(moved->entryVersion, changed->entryVersion);
    {
      const CollectedSamples samples;
      EXPECT_EQ(samples.sumInstance("meta_cache.inode_access", "stat_lookup", "client"), 0);
      EXPECT_EQ(samples.sumInstance("meta_cache.dentry_access", "stat_lookup", "client"), 0);
    }
    auto inodeCopy = co_await meta.stat(this->getattr(id, changed->version));
    CO_ASSERT_OK(inodeCopy);
    EXPECT_EQ(inodeCopy->stat.id, InodeId::unchanged());

    // The name now leads elsewhere: the stale entry is resolved again.
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, PathAt(parent, "file"), AtFlags(), false}));
    auto replaced = co_await meta.create({SUPER_USER, PathAt(parent, "file"), {}, O_RDONLY, p700});
    CO_ASSERT_OK(replaced);
    auto renamed = co_await meta.stat(this->lookup(parent, "file", changed->entryVersion, id, changed->version));
    CO_ASSERT_OK(renamed);
    EXPECT_NE(renamed->stat.id, InodeId::unchanged());
    EXPECT_EQ(renamed->stat.id, replaced->stat.id);
    EXPECT_GT(renamed->entryVersion, changed->entryVersion);
  }());
}

TYPED_TEST(TestConditionalStat, BatchStat) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    std::vector<InodeId> ids;
    for (auto name : {"a", "b", "c"}) {
      auto created = co_await meta.create({SUPER_USER, name, {}, O_RDONLY, p644});
      CO_ASSERT_OK(created);
      ids.push_back(created->stat.id);
    }
    ids.push_back(InodeId(0xdeadbeef));  // missing

    auto first = co_await meta.batchStat({SUPER_USER, ids});
    CO_ASSERT_OK(first);
    CO_ASSERT_EQ(first->versions.size(), ids.size());
    for (size_t i = 0; i < 3; ++i) CO_ASSERT_NE(first->versions[i], 0);
    EXPECT_FALSE(first->inodes[3]);

    // a: current copy; b: stale copy, reloaded from FDB; c: no copy, local
    // entry; the missing id: no copy, FDB.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(ids[1]), AtFlags(), std::nullopt, std::nullopt, p755)));
    this->erase(ids[1]);
    BatchStatReq req(SUPER_USER, ids);
    req.cachedVersions = {first->versions[0], first->versions[1], 0, 0};
    CollectedSamples{};
    const auto reads = this->directory_.wordsRead.load();
    auto second = co_await meta.batchStat(req);
    CO_ASSERT_OK(second);
    // The two copies take one read; c's local entry is validated by its own.
    EXPECT_EQ(this->directory_.wordsRead - reads, 3);
    // The current copy is left out with its version echoed.
    EXPECT_EQ(second->versions,
              (std::vector<uint64_t>{first->versions[0], second->versions[1], first->versions[2], 0}));
    EXPECT_FALSE(second->inodes[0]);
    CO_ASSERT_TRUE(second->inodes[1]);
    EXPECT_EQ(second->inodes[1]->acl.perm, p755);
    EXPECT_GT(second->versions[1], first->versions[1]);
    EXPECT_TRUE(second->inodes[2]);
    EXPECT_FALSE(second->inodes[3]);
    const CollectedSamples samples;
    // a's copy is current, c is a local hit; b (dropped locally) and the
    // missing id are read from FDB.
    EXPECT_EQ(samples.sumInstance("meta_cache.inode_access", "batchStat", "client"), 1);
    EXPECT_EQ(samples.sumInstance("meta_cache.inode_access", "batchStat", "hit"), 1);
    EXPECT_EQ(samples.sumInstance("meta_cache.inode_access", "batchStat", "absent"), 2);
    EXPECT_EQ(samples.sumInstance("meta_cache.inode_access", "batchStat"), 4);
    // Only the loaded items are response items; a not-modified one carries no type.
    EXPECT_EQ(samples.sum("meta_server.batch_stat_items"), 3);
  }());
}

TYPED_TEST(TestConditionalStat, CreateAndOpenLabelTheirReplies) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    // A single-name create runs in its parent's batch: the new inode and entry
    // are labeled with the commit, and both copies are current right away.
    auto created = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    const auto id = created->stat.id;
    CO_ASSERT_NE(created->version, 0);
    CO_ASSERT_NE(created->entryVersion, 0);
    auto byId = co_await meta.stat(this->getattr(id, created->version));
    CO_ASSERT_OK(byId);
    EXPECT_EQ(byId->stat.id, InodeId::unchanged());
    auto byName =
        co_await meta.stat(this->lookup(InodeId::root(), "file", created->entryVersion, id, created->version));
    CO_ASSERT_OK(byName);
    EXPECT_EQ(byName->stat.id, InodeId::unchanged());

    // An open that writes nothing is labeled with its read version; by id it
    // names no entry.
    auto opened = co_await meta.open({SUPER_USER, PathAt(id), std::nullopt, O_RDONLY});
    CO_ASSERT_OK(opened);
    CO_ASSERT_NE(opened->version, 0);
    EXPECT_EQ(opened->entryVersion, 0);
    auto again = co_await meta.stat(this->getattr(id, opened->version));
    CO_ASSERT_OK(again);
    EXPECT_EQ(again->stat.id, InodeId::unchanged());
  }());
}

TYPED_TEST(TestConditionalStat, BatchedWritesLabelTheStoredInode) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644});
    CO_ASSERT_OK(created);
    const auto id = created->stat.id;

    // A setattr by id runs in the inode's batch, which stores what it returns.
    auto set = co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, PathAt(id), AtFlags(), std::nullopt, std::nullopt, p755));
    CO_ASSERT_OK(set);
    CO_ASSERT_NE(set->version, 0);
    auto afterSet = co_await meta.stat(this->getattr(id, set->version));
    CO_ASSERT_OK(afterSet);
    EXPECT_EQ(afterSet->stat.id, InodeId::unchanged());

    // So does a sync that writes, here its mtime.
    auto synced = co_await meta.sync(SyncReq(SUPER_USER, id, false, std::nullopt, SETATTR_TIME_NOW));
    CO_ASSERT_OK(synced);
    CO_ASSERT_GT(synced->version, set->version);
    auto afterSync = co_await meta.stat(this->getattr(id, synced->version));
    CO_ASSERT_OK(afterSync);
    EXPECT_EQ(afterSync->stat.id, InodeId::unchanged());

    // A batch that writes nothing does not label its reply.
    auto idle = co_await meta.sync(SyncReq(SUPER_USER, id, false, std::nullopt, std::nullopt));
    CO_ASSERT_OK(idle);
    EXPECT_EQ(idle->version, 0);
  }());
}

TYPED_TEST(TestConditionalStat, BatchedOpensLabelOnlyTheFinalCopy) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    this->config_.set_num_meta(1);  // the batch below runs on the parent's owner
    auto cluster = this->createCluster();
    auto &meta = cluster.meta().getOperator();
    auto created = co_await meta.create({SUPER_USER, "a", {}, O_EXCL, Permission(06777)});
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await meta.hardLink({SUPER_USER, created->stat.id, PathAt("b"), AtFlags(0)}));
    // Both names reach one inode in one batch. Only the other user's writable
    // open changes it (clearing the set-id bits), so it is stored once.
    auto open = [](const char *name, const UserInfo &user) {
      auto session = MetaTestHelper::randomSession();
      CreateReq req(user, PathAt(InodeId::root(), name), session, O_RDWR, Permission(0644));
      req.client = session.client;
      return req;
    };
    const UserInfo other{flat::Uid(42), flat::Gid(42), String()};
    BatchedOp::Waiter<CreateReq, CreateRsp> byOwner(open("a", SUPER_USER));
    BatchedOp::Waiter<CreateReq, CreateRsp> byOther(open("b", other));
    BatchedOp batch(cluster.meta().getStore(), InodeId::root());
    batch.add(byOwner);
    batch.add(byOther);
    auto txn = this->cacheAware_->createReadWriteTransaction();
    auto result = co_await batch.run(*txn);
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await txn->commit());
    batch.finish(result);

    // A labeled copy is exactly the stored inode; the last change's copy is.
    auto reader = this->kvEngine()->createReadonlyTransaction();
    auto stored = co_await Inode::snapshotLoad(*reader, created->stat.id);
    CO_ASSERT_OK(stored);
    CO_ASSERT_TRUE(stored->has_value());
    EXPECT_EQ(stored->value().acl.perm, Permission(0777));
    for (auto *waiter : {&byOwner, &byOther}) {
      auto rsp = waiter->getResult();
      CO_ASSERT_OK(rsp);
      if (rsp->version) EXPECT_EQ(rsp->stat, stored->value());
    }
    EXPECT_NE(byOther.getResult()->version, 0);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
