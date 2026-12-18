#include <fcntl.h>
#include <fmt/format.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <memory>
#include <utility>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/StatusCode.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Service.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Operation.h"
#include "meta/store/ops/BatchOperation.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestBatchPermissions : public MetaTestBase<KV> {};

using KVTypes = MetaKVTypes;
TYPED_TEST_SUITE(TestBatchPermissions, KVTypes);

TYPED_TEST(TestBatchPermissions, CreateRequiresParentSearchPermission) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = flat::UserInfo(Uid(1), Gid(1), String());
    auto directory = co_await meta.mkdirs({SUPER_USER, "directory", Permission(0222), false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    auto existing = co_await meta.create({SUPER_USER, PathAt(parent, "existing"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(existing);

    // The user can write the parent and read the existing file, but cannot search the parent.
    CO_ASSERT_ERROR(co_await meta.create({user, PathAt(parent, "new"), {}, O_RDONLY, p644}), MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await meta.create({user, PathAt(parent, "existing"), {}, O_RDONLY, p644}),
                    MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await meta.stat({SUPER_USER, PathAt(parent, "new"), AtFlags()}), MetaCode::kNotFound);
    auto unchanged = co_await meta.stat({SUPER_USER, PathAt(parent, "existing"), AtFlags()});
    CO_ASSERT_OK(unchanged);
    CO_ASSERT_EQ(unchanged->stat.id, existing->stat.id);
  }());
}

TYPED_TEST(TestBatchPermissions, MixedUsersKeepIndependentCreateResults) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto &store = cluster.meta().getStore();
    const auto owner = flat::UserInfo(Uid(1), Gid(1), String());
    const auto other = flat::UserInfo(Uid(2), Gid(2), String());
    auto directory = co_await meta.mkdirs({SUPER_USER, "directory", Permission(0722), false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, parent, AtFlags(), owner.uid, {}, {})));
    auto existing = co_await meta.create({SUPER_USER, PathAt(parent, "existing"), {}, O_RDONLY, p644});
    CO_ASSERT_OK(existing);

    BatchedOp::Waiter<CreateReq, CreateRsp> deniedNew({other, PathAt(parent, "new"), {}, O_RDONLY, p644});
    BatchedOp::Waiter<CreateReq, CreateRsp> allowedNew({owner, PathAt(parent, "new"), {}, O_RDONLY, p644});
    BatchedOp::Waiter<CreateReq, CreateRsp> deniedExisting({other, PathAt(parent, "existing"), {}, O_RDONLY, p644});
    BatchedOp::Waiter<CreateReq, CreateRsp> allowedExisting({owner, PathAt(parent, "existing"), {}, O_RDONLY, p644});
    BatchedOp batch(store, parent);
    batch.add(deniedNew);
    batch.add(allowedNew);
    batch.add(deniedExisting);
    batch.add(allowedExisting);
    auto txn = this->kvEngine()->createReadWriteTransaction();
    auto driver = OperationDriver(batch, Void{});
    CO_ASSERT_OK(co_await driver.run(std::move(txn), {}, false));

    CO_ASSERT_ERROR(deniedNew.getResult(), MetaCode::kNoPermission);
    CO_ASSERT_ERROR(deniedExisting.getResult(), MetaCode::kNoPermission);
    auto created = allowedNew.getResult();
    CO_ASSERT_OK(created);
    CO_ASSERT_EQ(created->stat.acl.uid, owner.uid);
    auto opened = allowedExisting.getResult();
    CO_ASSERT_OK(opened);
    CO_ASSERT_EQ(opened->stat.id, existing->stat.id);
    auto stored = co_await meta.stat({SUPER_USER, PathAt(parent, "new"), AtFlags()});
    CO_ASSERT_OK(stored);
    CO_ASSERT_EQ(stored->stat.id, created->stat.id);
  }());
}

TYPED_TEST(TestBatchPermissions, DeletedParentHidesUnauthorizedTargetBeforeReplayAndExclusiveChecks) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().gc().set_enable(false);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = UserInfo(Uid(42), Gid(42), String());
    auto directory = co_await meta.mkdirs({SUPER_USER, "deleted-permission-parent", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    const CreateReq original(user, PathAt(parent, "file"), {}, O_RDONLY | O_CREAT | O_EXCL, Permission(0000));
    CO_ASSERT_OK(co_await meta.create(original));
    CO_ASSERT_ERROR(co_await meta.open({user, original.path, {}, O_RDONLY}), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await meta.remove({SUPER_USER, "deleted-permission-parent", AtFlags(), true}));
    READ_ONLY_TRANSACTION({
      auto removed = co_await Inode::snapshotLoad(*txn, parent);
      CO_ASSERT_OK(removed);
      CO_ASSERT_TRUE(removed->has_value());
      CO_ASSERT_EQ(removed->value().nlink, 0);
    });

    // Held parent IDs can still address the child until GC. Both create paths
    // reject the removed parent before the target's restrictive mode or O_EXCL.
    const std::vector<PathAt> paths{PathAt(parent, "file"),
                                    PathAt(parent, "./file"),
                                    PathAt("/deleted-permission-parent/file")};
    for (const auto &path : paths) {
      auto replay = original;
      replay.path = path;
      CO_ASSERT_ERROR(co_await meta.create(replay), MetaCode::kNotFound);
      for (bool exclusive : {false, true}) {
        CreateReq fresh(user, path, {}, O_RDONLY | O_CREAT | (exclusive ? O_EXCL : 0), Permission(0000));
        CO_ASSERT_ERROR(co_await meta.create(fresh), MetaCode::kNotFound);
      }
    }
  }());
}

TYPED_TEST(TestBatchPermissions, InconsistentDirectoryEntryTypeIsRejectedBeforeOpenOrReplay) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto directory = co_await meta.mkdirs({SUPER_USER, "type-parent", p755, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    const CreateReq original(SUPER_USER, PathAt(parent, "z-bad"), {}, O_RDONLY, p644);
    auto created = co_await meta.create(original);
    CO_ASSERT_OK(created);
    for (size_t i = 0; i < 8; ++i) {
      CO_ASSERT_OK(co_await meta.hardLink(
          {SUPER_USER, created->stat.id, PathAt(parent, fmt::format("alias-{}", i)), AtFlags()}));
    }
    READ_WRITE_TRANSACTION_OK({
      auto entry = co_await DirEntry::load(*txn, parent, "z-bad");
      CO_ASSERT_OK(entry);
      CO_ASSERT_TRUE(entry->has_value());
      entry->value().type = InodeType::Directory;
      entry->value().dirAcl = created->stat.acl;
      CO_ASSERT_OK(co_await entry->value().store(*txn));
    });

    // Loading the inode through a directory entry validates both existence and
    // type, including the single-request batch and ordinary path-open paths.
    const std::vector<PathAt> paths{PathAt(parent, "z-bad"), PathAt("type-parent/z-bad"), PathAt("/type-parent/z-bad")};
    for (const auto &path : paths) {
      auto req = original;
      req.path = path;
      CO_ASSERT_ERROR(co_await meta.create(req), MetaCode::kInconsistent);
      CO_ASSERT_ERROR(co_await meta.open({SUPER_USER, path, {}, O_RDONLY}), MetaCode::kInconsistent);
    }

    // The first eight name groups are valid aliases. The ninth can only start
    // after one has loaded the shared inode, so it exercises the cache-hit check.
    BatchedOp batch(cluster.meta().getStore(), parent);
    std::vector<std::unique_ptr<BatchedOp::Waiter<CreateReq, CreateRsp>>> waiters;
    for (size_t i = 0; i < 8; ++i) {
      waiters.push_back(std::make_unique<BatchedOp::Waiter<CreateReq, CreateRsp>>(
          CreateReq(SUPER_USER, PathAt(parent, fmt::format("alias-{}", i)), {}, O_RDONLY, p644)));
      batch.add(*waiters.back());
    }
    BatchedOp::Waiter<CreateReq, CreateRsp> corrupt(original);
    batch.add(corrupt);
    const Void request;
    OperationDriver driver(batch, request);
    CO_ASSERT_ERROR(co_await driver.run(this->kvEngine()->createReadWriteTransaction(), {}, false),
                    MetaCode::kInconsistent);
    CO_ASSERT_TRUE(corrupt.baton.ready());
    CO_ASSERT_ERROR(corrupt.getResult(), MetaCode::kInconsistent);
  }());
}

TYPED_TEST(TestBatchPermissions, InodeSetAttrInvalidatesParentAclCache) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.set_num_meta(1);
    config.mock_meta().set_acl_cache_time(1_h);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    const auto user = flat::UserInfo(Uid(1), Gid(1), String());
    auto directory = co_await meta.mkdirs({SUPER_USER, "directory", p777, false});
    CO_ASSERT_OK(directory);
    const auto parent = directory->stat.id;
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, PathAt(parent, "file"), {}, O_RDONLY, p644}));

    // Path-based open always resolves the parent, filling the local ACL cache even when the
    // separate metadata read cache is enabled. Keep the same Meta server for chmod and open.
    CO_ASSERT_OK(co_await meta.open({user, PathAt(parent, "file"), {}, O_RDONLY}));
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, parent, AtFlags(), {}, {}, p700)));
    CO_ASSERT_ERROR(co_await meta.open({user, PathAt(parent, "file"), {}, O_RDONLY}), MetaCode::kNoPermission);

    // A rejected lookup caches the restrictive ACL too; granting access must invalidate that entry.
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setPermission(SUPER_USER, parent, AtFlags(), {}, {}, p777)));
    CO_ASSERT_OK(co_await meta.open({user, PathAt(parent, "file"), {}, O_RDONLY}));
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
