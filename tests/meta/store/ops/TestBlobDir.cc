#include <cstring>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Task.h>
#include <gtest/gtest.h>
#include <linux/fs.h>
#include <thread>

#include "common/net/ib/RDMABuf.h"
#include "common/utils/StatusCode.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {

template <typename KV>
class TestBlobDir : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestBlobDir, KVTypes);

MkdirsReq blobMkdirs(flat::UserInfo user, PathAt path, Permission perm, bool recursive = false) {
  return MkdirsReq(std::move(user), std::move(path), perm, recursive, std::nullopt, true /* blobDir */);
}

TYPED_TEST(TestBlobDir, Create) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_enable_blob_dir(true);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    // create a blob dir: layout must be assigned at mkdir time and the flag persisted
    auto mkdirResult = co_await meta.mkdirs(blobMkdirs(SUPER_USER, "blobs", p755, false));
    CO_ASSERT_OK(mkdirResult);
    auto &blobDir = mkdirResult->stat;
    CO_ASSERT_TRUE(blobDir.asDirectory().isBlobDir());
    CO_ASSERT_EQ(blobDir.asDirectory().blobDir->formatVersion, BlobDirInfo::kCurrentFormatVersion);
    CO_ASSERT_FALSE(blobDir.asDirectory().layout.empty());

    // stat back carries the flag (this is how clients verify against old meta servers)
    auto statResult = co_await meta.stat({SUPER_USER, "blobs", AtFlags()});
    CO_ASSERT_OK(statResult);
    CO_ASSERT_TRUE(statResult->stat.asDirectory().isBlobDir());
    CO_ASSERT_FALSE(statResult->stat.asDirectory().layout.empty());

    // a regular mkdir is not affected
    auto normalResult = co_await meta.mkdirs({SUPER_USER, "normal", p755, false});
    CO_ASSERT_OK(normalResult);
    CO_ASSERT_FALSE(normalResult->stat.asDirectory().isBlobDir());

    // recursive mkdirs: only the leaf becomes a blob dir
    auto recursiveResult = co_await meta.mkdirs(blobMkdirs(SUPER_USER, "a/b/blob", p755, true));
    CO_ASSERT_OK(recursiveResult);
    CO_ASSERT_TRUE(recursiveResult->stat.asDirectory().isBlobDir());
    for (auto path : {"a", "a/b"}) {
      auto middle = co_await meta.stat({SUPER_USER, path, AtFlags()});
      CO_ASSERT_OK(middle);
      CO_ASSERT_FALSE(middle->stat.asDirectory().isBlobDir());
    }
  }());
}

TYPED_TEST(TestBlobDir, CreateDisabled) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_enable_blob_dir(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    CO_ASSERT_ERROR(co_await meta.mkdirs(blobMkdirs(SUPER_USER, "blobs", p755, false)), StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "normal", p755, false}));
  }());
}

TYPED_TEST(TestBlobDir, Guards) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_enable_blob_dir(true);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    auto mkdirResult = co_await meta.mkdirs(blobMkdirs(SUPER_USER, "blobs", p755, false));
    CO_ASSERT_OK(mkdirResult);
    auto blobDirId = mkdirResult->stat.id;
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));

    // no file create, no subdirectory, no symlink, no hardlink into a blob dir
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, PathAt(blobDirId, "f"), {}, 0, p644}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.mkdirs({SUPER_USER, PathAt(blobDirId, "d"), p755, false}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.symlink({SUPER_USER, PathAt(blobDirId, "s"), "target"}), StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.hardLink({SUPER_USER, "file", PathAt(blobDirId, "l"), AtFlags(AT_SYMLINK_NOFOLLOW)}),
                    StatusCode::kNotSupported);

    // no rename into a blob dir
    CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, "file", PathAt(blobDirId, "f")}), StatusCode::kNotSupported);

    // layout is immutable
    auto layout = mkdirResult->stat.asDirectory().layout;
    CO_ASSERT_ERROR(co_await meta.setAttr(SetAttrReq::setLayout(SUPER_USER, "blobs", AtFlags(), layout)),
                    StatusCode::kNotSupported);

    // directory lock is meaningless on blob dirs
    CO_ASSERT_ERROR(co_await meta.lockDirectory({SUPER_USER, blobDirId, LockDirectoryReq::LockAction::TryLock}),
                    StatusCode::kNotSupported);

    // list returns an empty page instead of an error, blobs are not visible to meta
    auto listResult = co_await meta.list({SUPER_USER, "blobs"});
    CO_ASSERT_OK(listResult);
    CO_ASSERT_TRUE(listResult->entries.empty());

    // read-only open and stat still work
    CO_ASSERT_OK(co_await meta.open({SUPER_USER, "blobs", {}, O_DIRECTORY}));

    // renaming the blob dir itself is allowed: chunk ids depend on the inode id, not the path
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "blobs", "blobs2"}));
    auto statResult = co_await meta.stat({SUPER_USER, "blobs2", AtFlags()});
    CO_ASSERT_OK(statResult);
    CO_ASSERT_TRUE(statResult->stat.asDirectory().isBlobDir());
    CO_ASSERT_EQ(statResult->stat.id, blobDirId);
  }());
}

TYPED_TEST(TestBlobDir, RecursiveRemovePermission) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_enable_blob_dir(true);
    config.mock_meta().set_recursive_remove_check_owner(false);
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto user = flat::UserInfo(flat::Uid(1), flat::Gid(1));

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "share", p777, false}));
    auto created = co_await meta.mkdirs(blobMkdirs(SUPER_USER, "share/blobs", p755));
    CO_ASSERT_OK(created);
    // Parent permissions allow unlink, but do not authorize erasing blob contents.
    // Even an empty blob directory requires recursive permissions for this request.
    CO_ASSERT_ERROR(co_await meta.remove({user, "share/blobs", AtFlags(), true}), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await meta.stat({SUPER_USER, "share/blobs", AtFlags()}));
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, "share/blobs", AtFlags(), {}, {}, p777)));
    config.mock_meta().set_recursive_remove_check_owner(true);
    CO_ASSERT_ERROR(co_await meta.remove({user, "share/blobs", AtFlags(), true}), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "share/blobs", AtFlags(), true}));
  }());
}

TYPED_TEST(TestBlobDir, RecursiveGcPreservesProtectedBlobDirectories) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_enable_blob_dir(true);
    config.mock_meta().set_recursive_remove_perm_check(0);
    config.mock_meta().gc().set_enable(false);
    config.mock_meta().gc().set_scan_interval(10_ms);
    config.mock_meta().gc().set_blob_dir_gc_delay(0_s);
    config.mock_meta().gc().set_gc_file_delay(0_s);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto user = flat::UserInfo(flat::Uid(1), flat::Gid(1));
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "share", p777, false}));
    auto parent = co_await meta.mkdirs({user, "share/parent", p777, false});
    CO_ASSERT_OK(parent);
    auto denied = co_await meta.mkdirs(blobMkdirs(SUPER_USER, "share/parent/denied", p700));
    auto immutable = co_await meta.mkdirs(blobMkdirs(user, "share/parent/immutable", p755));
    CO_ASSERT_OK(denied);
    CO_ASSERT_OK(immutable);
    CO_ASSERT_OK(
        co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, "share/parent/immutable", IFlags(FS_IMMUTABLE_FL))));
    CO_ASSERT_OK(co_await meta.remove({user, "share/parent", AtFlags(), true}));
    config.mock_meta().gc().set_enable(true);

    for (const auto &created : {denied->stat, immutable->stat}) {
      bool moved = false;
      for (size_t attempt = 0; attempt < 100; ++attempt) {
        auto current = co_await meta.stat({SUPER_USER, PathAt(created.id), AtFlags()});
        CO_ASSERT_OK(current);
        if (current->stat.asDirectory().parent != parent->stat.id) {
          moved = true;
          CO_ASSERT_EQ(current->stat.nlink, 1);
          // Check the actual FDB namespace, including GC's internal mutations.
          READ_WRITE_TRANSACTION_NO_COMMIT({
            auto empty = co_await DirEntryList::checkEmpty(*txn, created.id);
            CO_ASSERT_OK(empty);
            CO_ASSERT_TRUE(*empty);
            auto orphanRoot = co_await meta.stat({SUPER_USER, "trash/gc-orphans", AtFlags()});
            CO_ASSERT_OK(orphanRoot);
            CO_ASSERT_EQ(current->stat.asDirectory().parent, orphanRoot->stat.id);
            auto prefix = fmt::format("{}-", created.id);
            const auto &name = current->stat.asDirectory().name;
            CO_ASSERT_TRUE(name.starts_with(prefix));
            CO_ASSERT_OK(Uuid::fromHexString(name.substr(prefix.size())));
            auto listed = co_await meta.list({SUPER_USER, PathAt(orphanRoot->stat.id)});
            CO_ASSERT_OK(listed);
            for (const auto &entry : listed->entries) CO_ASSERT_FALSE(entry.isSymlink());
          });
          break;
        }
        co_await folly::coro::sleep(100_ms);
      }
      CO_ASSERT_TRUE(moved);
    }
  }());
}

TYPED_TEST(TestBlobDir, OrphanRootsAreProtected) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_enable_blob_dir(true);
    config.mock_meta().set_recursive_remove_perm_check(0);
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    // Initialization creates fixed ordinary directories even when GC is disabled. Root cannot
    // remove or move either component, nor weaken their ownership/immutable protection.
    for (const auto *path : {"trash", "trash/gc-orphans"}) {
      auto root = co_await meta.stat({SUPER_USER, path, AtFlags()});
      CO_ASSERT_OK(root);
      CO_ASSERT_TRUE(root->stat.isDirectory());
      CO_ASSERT_FALSE(root->stat.isBlobDir());
      CO_ASSERT_EQ(root->stat.acl.uid, Uid(0));
      CO_ASSERT_EQ(root->stat.acl.gid, Gid(0));
      CO_ASSERT_TRUE(root->stat.acl.iflags & FS_IMMUTABLE_FL);
      CO_ASSERT_ERROR(co_await meta.remove({SUPER_USER, path, AtFlags(), true}), MetaCode::kNoPermission);
      CO_ASSERT_ERROR(co_await meta.rename({SUPER_USER, path, "moved-root"}), MetaCode::kNoPermission);
      CO_ASSERT_ERROR(co_await meta.setAttr(SetAttrReq::setIFlags(SUPER_USER, PathAt(root->stat.id), IFlags(0))),
                      MetaCode::kNoPermission);
      CO_ASSERT_ERROR(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, path, AtFlags(), Uid(1), {}, {})),
                      MetaCode::kNoPermission);
      CO_ASSERT_ERROR(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, path, AtFlags(), {}, Gid(1), {})),
                      MetaCode::kNoPermission);
      READ_ONLY_TRANSACTION({
        auto inode = co_await Inode::snapshotLoad(*txn, root->stat.id);
        CO_ASSERT_OK(inode);
        CO_ASSERT_TRUE(inode->has_value());
        auto entry = co_await (**inode).snapshotLoadDirEntry(*txn);
        CO_ASSERT_OK(entry);
        CO_ASSERT_EQ(entry->dirAcl, std::make_optional(root->stat.acl));
      });
    }

    // Protect the directories themselves; ordinary content can still be managed under them.
    auto child = co_await meta.mkdirs(blobMkdirs(SUPER_USER, "trash/gc-orphans/blob", p755));
    CO_ASSERT_OK(child);
    CO_ASSERT_TRUE(child->stat.isBlobDir());
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "trash/gc-orphans/blob", AtFlags(), true}));
    auto root = co_await meta.stat({SUPER_USER, "trash/gc-orphans", AtFlags()});
    CO_ASSERT_OK(root);
    CO_ASSERT_FALSE(root->stat.isBlobDir());
  }());
}

}  // namespace hf3fs::meta::server
