#include <chrono>
#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Task.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/StatusCode.h"
#include "fbs/meta/Service.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

// Requests built in tests carry no client features, like a legacy client's.
// Every call below that touches a special inode comes from a current client.
struct CurrentClient {
  MetaOperator &op;

  template <typename Req>
  static Req current(Req req) {
    req.clientFeatures = kSupportedClientFeatures;
    return req;
  }
  auto mknod(MknodReq req) { return op.mknod(current(std::move(req))); }
  auto stat(StatReq req) { return op.stat(current(std::move(req))); }
  auto open(OpenReq req) { return op.open(current(std::move(req))); }
  auto create(CreateReq req) { return op.create(current(std::move(req))); }
  auto mkdirs(MkdirsReq req) { return op.mkdirs(current(std::move(req))); }
  auto list(ListReq req) { return op.list(current(std::move(req))); }
  auto setAttr(SetAttrReq req) { return op.setAttr(current(std::move(req))); }
  auto hardLink(HardLinkReq req) { return op.hardLink(current(std::move(req))); }
  auto rename(RenameReq req) { return op.rename(current(std::move(req))); }
  auto remove(RemoveReq req) { return op.remove(current(std::move(req))); }
};

template <typename KV>
class TestMknod : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestMknod, KVTypes);

TYPED_TEST(TestMknod, Basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto meta = CurrentClient{cluster.meta().getOperator()};

    auto fifo = co_await meta.mknod({SUPER_USER, "fifo", p644, Special::Kind::Fifo});
    CO_ASSERT_OK(fifo);
    CO_ASSERT_TRUE(fifo->stat.isSpecial());
    CO_ASSERT_EQ(fifo->stat.asSpecial().kind, Special::Kind::Fifo);
    CO_ASSERT_EQ(fifo->stat.acl.perm, p644);
    CO_ASSERT_EQ(fifo->stat.nlink, 1);

    auto sock = co_await meta.mknod({SUPER_USER, "sock", p755, Special::Kind::Socket});
    CO_ASSERT_OK(sock);
    CO_ASSERT_EQ(sock->stat.asSpecial().kind, Special::Kind::Socket);

    auto stat = co_await meta.stat({SUPER_USER, "fifo", AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(stat);
    CO_ASSERT_EQ(stat->stat, fifo->stat);

    CO_ASSERT_ERROR(co_await meta.mknod({SUPER_USER, "fifo", p644, Special::Kind::Fifo}), MetaCode::kExists);
    CO_ASSERT_ERROR(co_await meta.mknod({SUPER_USER, "fifo/x", p644, Special::Kind::Fifo}), MetaCode::kNotDirectory);
    CO_ASSERT_ERROR(co_await meta.mknod({SUPER_USER, "bad", p644, Special::Kind(7)}), StatusCode::kInvalidArg);

    // nothing to open on 3FS, the kernel serves these itself
    CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, "fifo", {}, O_RDONLY}), MetaCode::kNotFile);
    CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, fifo->stat.id, {}, O_RDONLY}), MetaCode::kNotFile);
    CO_ASSERT_ERROR(co_await meta.create({SUPER_USER, "fifo", {}, O_RDONLY, p644}), MetaCode::kNotFile);
    CO_ASSERT_ERROR(co_await meta.mkdirs({SUPER_USER, "fifo/dir", p755, true}), MetaCode::kNotDirectory);

    auto list = co_await meta.list(ListReq(SUPER_USER, PathAt("/"), {}, -1, true));
    CO_ASSERT_OK(list);
    size_t found = 0;
    for (size_t i = 0; i < list->entries.size(); i++) {
      if (list->entries[i].name != "fifo" && list->entries[i].name != "sock") continue;
      found++;
      CO_ASSERT_EQ(list->entries[i].type, InodeType::Special);
      CO_ASSERT_EQ(list->entries[i].specialKind, list->inodes[i].asSpecial().kind);
      CO_ASSERT_TRUE(list->inodes[i].isSpecial());
    }
    CO_ASSERT_EQ(found, 2);

    // chmod works like on any inode
    auto chmod = co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER,
                                                                 "fifo",
                                                                 AtFlags(AT_SYMLINK_NOFOLLOW),
                                                                 std::nullopt,
                                                                 std::nullopt,
                                                                 Permission(0600)));
    CO_ASSERT_OK(chmod);
    CO_ASSERT_EQ(chmod->stat.acl.perm, Permission(0600));
  }());
}

TYPED_TEST(TestMknod, LinkRenameRemove) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().gc().set_enable(false);
    config.mock_meta().gc().set_gc_directory_delay(0_s);
    config.mock_meta().gc().set_gc_file_delay(0_s);
    auto cluster = this->createMockCluster(config);
    auto meta = CurrentClient{cluster.meta().getOperator()};

    auto fifo = co_await meta.mknod({SUPER_USER, "fifo", p644, Special::Kind::Fifo});
    CO_ASSERT_OK(fifo);
    auto id = fifo->stat.id;

    auto link = co_await meta.hardLink({SUPER_USER, "fifo", "fifo-link", AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(link);
    CO_ASSERT_EQ(link->stat.id, id);
    CO_ASSERT_EQ(link->stat.nlink, 2);

    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "fifo-link", "fifo-renamed"}));
    auto renamed = co_await meta.stat({SUPER_USER, "fifo-renamed", AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(renamed);
    CO_ASSERT_EQ(renamed->stat.id, id);
    // the entry kind survives hardlink and rename
    READ_ONLY_TRANSACTION({
      auto entry = co_await DirEntry::snapshotLoad(*txn, InodeId::root(), "fifo-renamed");
      CO_ASSERT_OK(entry);
      CO_ASSERT_TRUE(entry->has_value());
      CO_ASSERT_EQ((*entry)->type, InodeType::Special);
      CO_ASSERT_EQ((*entry)->specialKind, std::optional(Special::Kind::Fifo));
    });

    // rmdir (type-checked, as FUSE sends it) on a special file is rejected, unlink removes the name
    CO_ASSERT_ERROR(co_await meta.remove({SUPER_USER, "fifo", AtFlags(AT_REMOVEDIR), false, true}),
                    MetaCode::kNotDirectory);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "fifo", AtFlags(), false}));
    auto left = co_await meta.stat({SUPER_USER, "fifo-renamed", AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(left);
    CO_ASSERT_EQ(left->stat.nlink, 1);

    // removing the last link drops the inode right away, as for symlinks
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "fifo-renamed", AtFlags(), false}));
    READ_ONLY_TRANSACTION({
      CO_ASSERT_ERROR((co_await Inode::snapshotLoad(*txn, id)).then(checkMetaFound<Inode>), MetaCode::kNotFound);
    });

    // a file renamed over a special file replaces it
    CO_ASSERT_OK(co_await meta.mknod({SUPER_USER, "sock", p644, Special::Kind::Socket}));
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, p644}));
    CO_ASSERT_OK(co_await meta.rename({SUPER_USER, "file", "sock"}));
    auto replaced = co_await meta.stat({SUPER_USER, "sock", AtFlags(AT_SYMLINK_NOFOLLOW)});
    CO_ASSERT_OK(replaced);
    CO_ASSERT_TRUE(replaced->stat.isFile());

    // recursive removal through GC reclaims special inodes inside the tree
    auto dir = co_await meta.mkdirs({SUPER_USER, "dir/sub", p755, true});
    CO_ASSERT_OK(dir);
    auto nested = co_await meta.mknod({SUPER_USER, "dir/sub/fifo", p644, Special::Kind::Fifo});
    CO_ASSERT_OK(nested);
    auto nestedSock = co_await meta.mknod({SUPER_USER, "dir/sock", p644, Special::Kind::Socket});
    CO_ASSERT_OK(nestedSock);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "dir", AtFlags(), true}));

    config.mock_meta().gc().set_enable(true);
    std::this_thread::sleep_for(std::chrono::seconds(2));

    READ_ONLY_TRANSACTION({
      for (auto inodeId : {dir->stat.id, nested->stat.id, nestedSock->stat.id}) {
        CO_ASSERT_ERROR((co_await Inode::snapshotLoad(*txn, inodeId)).then(checkMetaFound<Inode>), MetaCode::kNotFound);
      }
    });
  }());
}

// A client without SpecialInode can't decode such inodes: they fail by name only,
// while listings and batch stats of their directory keep working.
TYPED_TEST(TestMknod, LegacyClient) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    constexpr int pageSize = 32;  // matches the page size of the RealCacheFDB fixture
    config.mock_meta().meta_cache().set_list_page_size(pageSize);
    auto cluster = this->createMockCluster(config);
    auto meta = CurrentClient{cluster.meta().getOperator()};
    auto &legacy = cluster.meta().getOperator();
    auto legacyReq = []<typename Req>(Req req) {
      req.clientFeatures = kSupportedClientFeatures & ~uint8_t(ClientFeature::SpecialInode);
      return req;
    };

    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", p755, false}));
    auto file = co_await meta.create({SUPER_USER, "dir/a", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file);
    auto sock = co_await meta.mknod({SUPER_USER, "dir/b", p644, Special::Kind::Socket});
    CO_ASSERT_OK(sock);
    auto file2 = co_await meta.create({SUPER_USER, "dir/c", {}, O_RDONLY, p644});
    CO_ASSERT_OK(file2);

    CO_ASSERT_ERROR(co_await legacy.mknod(legacyReq(MknodReq{SUPER_USER, "dir/d", p644, Special::Kind::Fifo})),
                    StatusCode::kNotSupported);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, "dir/d", AtFlags(AT_SYMLINK_NOFOLLOW)}), MetaCode::kNotFound);

    CO_ASSERT_ERROR(co_await legacy.stat(legacyReq(StatReq{SUPER_USER, "dir/b", AtFlags(AT_SYMLINK_NOFOLLOW)})),
                    StatusCode::kNotSupported);
    CO_ASSERT_OK(co_await legacy.stat(legacyReq(StatReq{SUPER_USER, "dir/a", AtFlags(AT_SYMLINK_NOFOLLOW)})));

    // names alone stay listed
    auto names = co_await legacy.list(legacyReq(ListReq(SUPER_USER, PathAt("dir"), {}, -1, false)));
    CO_ASSERT_OK(names);
    CO_ASSERT_EQ(names->entries.size(), 3);

    // with attributes the special entry is left out, keeping entries and inodes aligned
    auto list = co_await legacy.list(legacyReq(ListReq(SUPER_USER, PathAt("dir"), {}, -1, true)));
    CO_ASSERT_OK(list);
    CO_ASSERT_EQ(list->entries.size(), 2);
    CO_ASSERT_EQ(list->inodes.size(), 2);
    CO_ASSERT_EQ(list->entries[0].name, "a");
    CO_ASSERT_EQ(list->inodes[0].id, file->stat.id);
    CO_ASSERT_EQ(list->entries[1].name, "c");
    CO_ASSERT_EQ(list->inodes[1].id, file2->stat.id);

    // Fill the page after "a" with sockets so that "c" can only be reached by advancing the cursor.
    for (int i = 1; i < pageSize; ++i) {
      CO_ASSERT_OK(co_await meta.mknod({SUPER_USER, fmt::format("dir/b{}", i), p644, Special::Kind::Socket}));
    }
    auto request = ListReq(SUPER_USER, PathAt("dir"), "a", pageSize, true);
    auto current = co_await meta.list(request);
    CO_ASSERT_OK(current);
    CO_ASSERT_TRUE(current->more);
    CO_ASSERT_EQ(current->entries.size(), pageSize);
    CO_ASSERT_EQ(current->inodes.size(), pageSize);
    for (const auto &inode : current->inodes) CO_ASSERT_TRUE(inode.isSpecial());

    auto paged = co_await legacy.list(legacyReq(request));
    CO_ASSERT_OK(paged);
    CO_ASSERT_EQ(paged->entries.size(), 1);
    CO_ASSERT_EQ(paged->entries[0].name, "c");
    CO_ASSERT_EQ(paged->inodes.size(), 1);
    CO_ASSERT_EQ(paged->inodes[0].id, file2->stat.id);

    auto batch =
        co_await legacy.batchStat(legacyReq(BatchStatReq(SUPER_USER, {file->stat.id, sock->stat.id, file2->stat.id})));
    CO_ASSERT_OK(batch);
    CO_ASSERT_EQ(batch->inodes.size(), 3);
    CO_ASSERT_TRUE(batch->inodes[0].has_value());
    CO_ASSERT_FALSE(batch->inodes[1].has_value());
    CO_ASSERT_TRUE(batch->inodes[2].has_value());

    auto byPath = co_await legacy.batchStatByPath(
        legacyReq(BatchStatByPathReq(SUPER_USER,
                                     {PathAt("dir/a"), PathAt("dir/b"), PathAt("dir/c")},
                                     AtFlags(AT_SYMLINK_NOFOLLOW))));
    CO_ASSERT_OK(byPath);
    CO_ASSERT_EQ(byPath->inodes.size(), 3);
    CO_ASSERT_OK(byPath->inodes[0]);
    CO_ASSERT_ERROR(byPath->inodes[1], StatusCode::kNotSupported);
    CO_ASSERT_OK(byPath->inodes[2]);

    // unlinking the name needs no inode in the reply
    CO_ASSERT_OK(co_await legacy.remove(legacyReq(RemoveReq{SUPER_USER, "dir/b", AtFlags(), false})));
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
