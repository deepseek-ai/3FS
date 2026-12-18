#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/json.h>
#include <gtest/gtest.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "core/user/UserStore.h"
#include "core/user_token/UserToken.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

// Users with the chown-transfer capability transferring inodes they own to other users (SetAttr::chownTransfer).
namespace hf3fs::meta::server {
namespace {

const Gid kShared(5000);   // a supplementary group of alice
const Gid kSender(5100);   // a supplementary group of the sender
const Gid kForeign(7777);  // nobody's group
const flat::UserCapabilities kTransfer(flat::UserCapabilities::kChownTransfer);

template <typename KV>
class TestChownTransfer : public MetaTestBase<KV> {
 protected:
  struct Users {
    flat::UserInfo root, sender, alice, bob, admin, sender2;
  };

  CoTask<Users> addUsers() {
    Users users;
    auto txn = this->kvEngine()->createReadWriteTransaction();
    core::UserStore store;
    auto add =
        [&](Uid uid, const char *name, std::vector<Gid> groups, bool root, bool admin, flat::UserCapabilities caps)
        -> CoTask<flat::UserInfo> {
      auto attr = co_await store.addUser(*txn, uid, name, std::move(groups), root, admin, {}, caps);
      EXPECT_TRUE(attr.hasValue());
      co_return flat::UserInfo(attr->uid, attr->gid, attr->token);
    };
    users.root = co_await add(Uid(0), "root", {}, true, true, {});
    users.sender = co_await add(Uid(10), "sender", {kSender}, false, false, kTransfer);
    users.alice = co_await add(Uid(20), "alice", {kShared}, false, false, {});
    users.bob = co_await add(Uid(30), "bob", {}, false, false, {});
    users.admin = co_await add(Uid(40), "admin", {}, false, true, {});
    users.sender2 = co_await add(Uid(50), "sender2", {}, false, false, kTransfer);
    EXPECT_TRUE((co_await txn->commit()).hasValue());
    co_return users;
  }
};

// RealCacheFDB warms its cache with an unauthenticated stat, which the authenticated tests reject.
using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestChownTransfer, KVTypes);

MockCluster::Config authenticated() {
  MockCluster::Config config;
  config.mock_meta().set_authenticate(true);
  return config;
}

CoTryTask<SetAttrRsp> chown(MetaOperator &meta,
                            const flat::UserInfo &user,
                            InodeId inode,
                            std::optional<Uid> uid,
                            std::optional<Gid> gid = std::nullopt,
                            std::optional<Permission> perm = std::nullopt) {
  co_return co_await meta.setAttr(SetAttrReq::setPermission(user, PathAt(inode), AtFlags(), uid, gid, perm));
}

CoTryTask<Inode> statOf(MetaOperator &meta, const flat::UserInfo &root, InodeId inode) {
  auto res = co_await meta.stat({root, PathAt(inode), AtFlags()});
  CO_RETURN_ON_ERROR(res);
  co_return res->stat;
}

// A world-writable directory where the sender produces its output.
CoTask<void> makeWorkDir(MetaOperator &meta, const flat::UserInfo &root) {
  CO_ASSERT_OK(co_await meta.mkdirs({root, "work", Permission(0777), false}));
}

TYPED_TEST(TestChownTransfer, ConcurrentCapabilityUpdates) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto users = co_await this->addUsers();
    core::UserStore store;
    using Op = core::UserStore::CapsOperation;
    auto update = [&](auto &txn, Op op, flat::UserCapabilities mask) {
      return store.setUserAttr(*txn, users.sender.uid, {}, nullptr, {}, {}, mask, op);
    };

    auto grant = this->kvEngine()->createReadWriteTransaction();
    auto revoke = this->kvEngine()->createReadWriteTransaction();
    CO_ASSERT_OK(co_await update(grant, Op::Add, 0x100));
    CO_ASSERT_OK(co_await update(revoke, Op::Remove, kTransfer));
    CO_ASSERT_OK(co_await grant->commit());
    CO_ASSERT_ERROR(co_await revoke->commit(), TransactionCode::kConflict);

    revoke = this->kvEngine()->createReadWriteTransaction();
    auto result = co_await update(revoke, Op::Remove, kTransfer);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->capabilities.toUnderType(), 0x100u);
    CO_ASSERT_OK(co_await revoke->commit());
  }());
}

TYPED_TEST(TestChownTransfer, TransferAnyInodeType) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeWorkDir(meta, users.root);

    auto file = co_await meta.create({users.sender, "work/file", {}, O_RDONLY, Permission(S_ISUID | S_ISGID | 0755)});
    CO_ASSERT_OK(file);
    auto dir = co_await meta.mkdirs({users.sender, "work/dir", Permission(S_ISGID | 0775), false});
    CO_ASSERT_OK(dir);
    auto link = co_await meta.symlink({users.sender, "work/link", "file"});
    CO_ASSERT_OK(link);
    CO_ASSERT_FALSE(file->stat.originalOwner.has_value());

    for (auto id : {file->stat.id, dir->stat.id, link->stat.id}) {
      auto transferred = co_await chown(meta, users.sender, id, users.alice.uid, users.alice.gid);
      CO_ASSERT_OK(transferred);
      auto inode = co_await statOf(meta, users.root, id);
      CO_ASSERT_OK(inode);
      CO_ASSERT_EQ(inode->acl.uid, users.alice.uid);
      CO_ASSERT_EQ(inode->acl.gid, users.alice.gid);
      CO_ASSERT_EQ(inode->originalOwner, std::optional<Uid>(users.sender.uid));
      // Set-ID bits never survive a transfer, directories included.
      CO_ASSERT_EQ(inode->acl.perm & (S_ISUID | S_ISGID), 0u);
    }
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, file->stat.id)).acl.perm.toUnderType(), 0755u);
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, dir->stat.id)).acl.perm.toUnderType(), 0775u);
    // The directory entry carries the new ACL as well.
    auto entry = co_await meta.stat({users.root, "work/dir", AtFlags()});
    CO_ASSERT_OK(entry);
    CO_ASSERT_EQ(entry->stat.acl.uid, users.alice.uid);

    // The new owner keeps ordinary owner rights; the sender lost them and can't take the inode back.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(users.alice, PathAt(file->stat.id), AtFlags(), {}, {}, Permission(0700))));
    CO_ASSERT_ERROR(co_await chown(meta, users.sender, file->stat.id, users.sender.uid), MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await chown(meta, users.sender, file->stat.id, users.bob.uid), MetaCode::kNoPermission);

    // The first transfer is recorded for good, whoever changes the owner later.
    CO_ASSERT_OK(co_await chown(meta, users.root, file->stat.id, users.bob.uid));
    auto rechowned = co_await statOf(meta, users.root, file->stat.id);
    CO_ASSERT_OK(rechowned);
    CO_ASSERT_EQ(rechowned->acl.uid, users.bob.uid);
    CO_ASSERT_EQ(rechowned->originalOwner, std::optional<Uid>(users.sender.uid));
  }());
}

TYPED_TEST(TestChownTransfer, TargetValidation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeWorkDir(meta, users.root);

    auto file = co_await meta.create({users.sender, "work/file", {}, O_RDONLY, Permission(0644)});
    CO_ASSERT_OK(file);
    auto id = file->stat.id;
    // Root, admin and chown-transfer users, and unknown users, can't be targets.
    for (auto uid : {Uid(0), users.admin.uid, users.sender2.uid, Uid(999)}) {
      CO_ASSERT_ERROR(co_await chown(meta, users.sender, id, uid), MetaCode::kNoPermission);
    }
    // Set-ID bits can't be granted in the same request.
    CO_ASSERT_ERROR(co_await chown(meta, users.sender, id, users.alice.uid, std::nullopt, Permission(S_ISUID | 0755)),
                    MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await chown(meta, users.sender, id, users.alice.uid, std::nullopt, Permission(S_ISGID | 0755)),
                    MetaCode::kNoPermission);
    auto unchanged = co_await statOf(meta, users.root, id);
    CO_ASSERT_OK(unchanged);
    CO_ASSERT_EQ(unchanged->acl.uid, users.sender.uid);
    CO_ASSERT_FALSE(unchanged->originalOwner.has_value());

    // A read-only token of the sender can't transfer.
    auto readonly = core::deriveReadonlyToken(users.sender.token);
    CO_ASSERT_OK(readonly);
    CO_ASSERT_ERROR(
        co_await chown(meta, flat::UserInfo(users.sender.uid, users.sender.gid, *readonly), id, users.alice.uid),
        StatusCode::kReadOnlyMode);

    // A mode without set-ID bits may go with the transfer.
    CO_ASSERT_OK(co_await chown(meta, users.sender, id, users.alice.uid, std::nullopt, Permission(0600)));
    auto transferred = co_await statOf(meta, users.root, id);
    CO_ASSERT_OK(transferred);
    CO_ASSERT_EQ(transferred->acl.uid, users.alice.uid);
    CO_ASSERT_EQ(transferred->acl.gid, users.sender.gid);
    CO_ASSERT_EQ(transferred->acl.perm.toUnderType(), 0600u);
  }());
}

TYPED_TEST(TestChownTransfer, GroupRules) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeWorkDir(meta, users.root);

    auto create = [&](const char *name) -> CoTryTask<InodeId> {
      auto res = co_await meta.create({users.sender, std::string("work/") + name, {}, O_RDONLY, Permission(0644)});
      CO_RETURN_ON_ERROR(res);
      co_return res->stat.id;
    };
    auto gidOf = [&](InodeId id) -> CoTask<Gid> { co_return (*co_await statOf(meta, users.root, id)).acl.gid; };

    // A transfer may pick a group of the new owner or of the sender, but no other group.
    auto f1 = co_await create("f1"), f2 = co_await create("f2"), f3 = co_await create("f3");
    CO_ASSERT_OK(f1);
    CO_ASSERT_OK(f2);
    CO_ASSERT_OK(f3);
    CO_ASSERT_OK(co_await chown(meta, users.sender, *f1, users.alice.uid, kShared));
    CO_ASSERT_EQ(co_await gidOf(*f1), kShared);
    CO_ASSERT_OK(co_await chown(meta, users.sender, *f2, users.alice.uid, kSender));
    CO_ASSERT_EQ(co_await gidOf(*f2), kSender);
    CO_ASSERT_ERROR(co_await chown(meta, users.sender, *f3, users.alice.uid, kForeign), MetaCode::kNoPermission);
    // The target's groups are no privilege without a transfer: a plain chgrp follows the owner rule.
    CO_ASSERT_ERROR(co_await chown(meta, users.sender, *f3, std::nullopt, kShared), MetaCode::kNoPermission);
    CO_ASSERT_OK(co_await chown(meta, users.sender, *f3, std::nullopt, kSender));
    CO_ASSERT_EQ(co_await gidOf(*f3), kSender);
  }());
}

TYPED_TEST(TestChownTransfer, OnlyUserStoreGrantsCapabilities) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // An ordinary user can't transfer, even claiming the capability.
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeWorkDir(meta, users.root);
    auto file = co_await meta.create({users.bob, "work/file", {}, O_RDONLY, Permission(0644)});
    CO_ASSERT_OK(file);
    auto bob = users.bob;
    bob.capabilities = kTransfer;
    CO_ASSERT_ERROR(co_await chown(meta, users.bob, file->stat.id, users.alice.uid), MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await chown(meta, bob, file->stat.id, users.alice.uid), MetaCode::kNoPermission);
  }());
}

TYPED_TEST(TestChownTransfer, AllowAnyUidLoadsCapabilities) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // FUSE sends every caller's uid/gid with the mount's root token; this mode trusts them without loading the user,
    // so meta loads the capabilities of the claimed uid for a possible transfer.
    auto config = authenticated();
    CO_ASSERT_TRUE(config.mock_meta().set_authenticate_allow_any_uid(true));
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeWorkDir(meta, users.root);
    auto as = [&](const flat::UserInfo &user) { return flat::UserInfo(user.uid, user.gid, users.root.token); };

    auto create = [&](const flat::UserInfo &user, const char *name) -> CoTryTask<InodeId> {
      auto res = co_await meta.create({user, std::string("work/") + name, {}, O_RDONLY, Permission(0644)});
      CO_RETURN_ON_ERROR(res);
      co_return res->stat.id;
    };
    // The root token acting as the sender, with a group of the target: FUSE sends no supplementary groups.
    auto file = co_await create(as(users.sender), "file");
    CO_ASSERT_OK(file);
    CO_ASSERT_OK(co_await chown(meta, as(users.sender), *file, users.alice.uid, kShared));
    auto transferred = co_await statOf(meta, users.root, *file);
    CO_ASSERT_OK(transferred);
    CO_ASSERT_EQ(transferred->acl.uid, users.alice.uid);
    CO_ASSERT_EQ(transferred->acl.gid, kShared);
    CO_ASSERT_EQ(transferred->originalOwner, std::optional<Uid>(users.sender.uid));
    // The sender's own token takes the ordinary authentication path.
    auto own = co_await create(users.sender, "own");
    CO_ASSERT_OK(own);
    CO_ASSERT_OK(co_await chown(meta, users.sender, *own, users.alice.uid));

    // Users without the capability, registered or not, and targets that are not allowed stay rejected.
    auto bobs = co_await create(as(users.bob), "bob");
    CO_ASSERT_OK(bobs);
    CO_ASSERT_ERROR(co_await chown(meta, as(users.bob), *bobs, users.alice.uid), MetaCode::kNoPermission);
    const flat::UserInfo stranger(Uid(77), Gid(77), users.root.token);
    auto strangers = co_await create(stranger, "stranger");
    CO_ASSERT_OK(strangers);
    CO_ASSERT_ERROR(co_await chown(meta, stranger, *strangers, users.alice.uid), MetaCode::kNoPermission);
    auto other = co_await create(as(users.sender), "other");
    CO_ASSERT_OK(other);
    for (auto uid : {Uid(0), users.admin.uid, users.sender2.uid, Uid(999)}) {
      CO_ASSERT_ERROR(co_await chown(meta, as(users.sender), *other, uid), MetaCode::kNoPermission);
    }
  }());
}

TYPED_TEST(TestChownTransfer, NoCapabilitiesWithoutAuthentication) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Without authentication nobody has capabilities.
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "work", Permission(0777), false}));
    flat::UserInfo sender(Uid(10), Gid(10), "");
    auto file = co_await meta.create({sender, "work/file", {}, O_RDONLY, Permission(0644)});
    CO_ASSERT_OK(file);
    sender.capabilities = kTransfer;
    CO_ASSERT_ERROR(co_await chown(meta, sender, file->stat.id, Uid(20)), MetaCode::kNoPermission);
  }());
}

TYPED_TEST(TestChownTransfer, JsonChown) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeWorkDir(meta, users.root);

    auto jsonRsp =
        [&](const flat::UserInfo &user, folly::dynamic args, std::optional<InodeId> bound) -> CoTryTask<JsonRsp> {
      auto payload = folly::toJson(folly::dynamic::object("op", "chown")("args", std::move(args)));
      JsonReq req(user, std::move(payload), false);
      req.maxResponseSize = 4096;
      req.inode = bound;
      co_return co_await meta.jsonRequest(std::move(req));
    };
    auto json = [&](const flat::UserInfo &user,
                    folly::dynamic args,
                    std::optional<InodeId> bound) -> CoTryTask<folly::dynamic> {
      auto rsp = co_await jsonRsp(user, std::move(args), bound);
      CO_RETURN_ON_ERROR(rsp);
      co_return folly::parseJson(rsp->payload);
    };

    auto file = co_await meta.create({users.sender, "work/file", {}, O_RDONLY, Permission(0644)});
    CO_ASSERT_OK(file);
    auto link = co_await meta.symlink({users.sender, "work/link", "file"});
    CO_ASSERT_OK(link);

    // The fd binding names the target.
    auto transferred =
        co_await json(users.sender,
                      folly::dynamic::object("uid", users.alice.uid.toUnderType())("gid", kShared.toUnderType()),
                      file->stat.id);
    CO_ASSERT_OK(transferred);
    CO_ASSERT_EQ((*transferred)["uid"].asInt(), users.alice.uid.toUnderType());
    CO_ASSERT_EQ((*transferred)["gid"].asInt(), kShared.toUnderType());
    CO_ASSERT_EQ((*transferred)["original_owner"].asInt(), users.sender.uid.toUnderType());
    CO_ASSERT_EQ((*transferred)["inode"].asString(), file->stat.id.toHexString());

    // Unbound requests and args.inode are rejected for all inode types, including symlinks.
    folly::dynamic linkArgs =
        folly::dynamic::object("inode", int64_t(link->stat.id.u64()))("uid", users.alice.uid.toUnderType());
    CO_ASSERT_ERROR(co_await json(users.sender, linkArgs, std::nullopt), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(
        co_await json(users.root,
                      folly::dynamic::object("inode", link->stat.id.toHexString())("uid", users.bob.uid.toUnderType()),
                      std::nullopt),
        StatusCode::kInvalidArg);
    auto dir = co_await meta.mkdirs({users.sender, "work/dir", Permission(0755), false});
    CO_ASSERT_OK(dir);
    for (auto id : {file->stat.id, dir->stat.id}) {
      CO_ASSERT_ERROR(
          co_await json(users.root,
                        folly::dynamic::object("inode", int64_t(id.u64()))("uid", users.bob.uid.toUnderType()),
                        std::nullopt),
          StatusCode::kInvalidArg);
    }
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, link->stat.id)).acl.uid, users.sender.uid);
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, dir->stat.id)).acl.uid, users.sender.uid);

    // Permission errors and invalid arguments.
    auto other = co_await meta.create({users.sender, "work/other", {}, O_RDONLY, Permission(0644)});
    CO_ASSERT_OK(other);
    auto otherId = other->stat.id;
    CO_ASSERT_ERROR(co_await json(users.sender, folly::dynamic::object("uid", 0), otherId), MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await json(users.bob, folly::dynamic::object("uid", users.alice.uid.toUnderType()), otherId),
                    MetaCode::kNoPermission);
    CO_ASSERT_ERROR(co_await json(users.sender, folly::dynamic(folly::dynamic::object()), otherId),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender, folly::dynamic::object("uid", -1), otherId), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender, folly::dynamic::object("uid", "20"), otherId), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender, folly::dynamic::object("uid", 20), std::nullopt),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(
        co_await json(users.sender, folly::dynamic::object("inode", int64_t(otherId.u64()))("uid", 20), file->stat.id),
        StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender,
                                  folly::dynamic::object("inode", int64_t(InodeId::metaJson().u64()))("uid", 20),
                                  std::nullopt),
                    StatusCode::kInvalidArg);
    // Virtual inodes have no owner to change, bound or named.
    CO_ASSERT_ERROR(co_await json(users.sender, folly::dynamic::object("uid", 20), InodeId::metaJson()),
                    StatusCode::kInvalidArg);
    // Write operations need a writable token.
    auto readonly = core::deriveReadonlyToken(users.sender.token);
    CO_ASSERT_OK(readonly);
    CO_ASSERT_ERROR(co_await json(flat::UserInfo(users.sender.uid, users.sender.gid, *readonly),
                                  folly::dynamic::object("uid", users.alice.uid.toUnderType()),
                                  otherId),
                    StatusCode::kReadOnlyMode);

    // Parent directory fd + args.name (fchownat with AT_SYMLINK_NOFOLLOW): works on 0000 files, dirs, and symlinks.
    auto workDir = co_await meta.stat({users.root, "work", AtFlags()});
    CO_ASSERT_OK(workDir);
    auto workId = workDir->stat.id;

    auto secret = co_await meta.create({users.sender, "work/secret", {}, O_RDONLY, Permission(0000)});
    CO_ASSERT_OK(secret);
    auto secretRaw = co_await jsonRsp(
        users.sender,
        folly::dynamic::object("name", "secret")("uid", users.alice.uid.toUnderType())("gid", kShared.toUnderType()),
        workId);
    CO_ASSERT_OK(secretRaw);
    CO_ASSERT_EQ(secretRaw->invalidatedInodes, std::vector<InodeId>{secret->stat.id});
    auto secretRsp = folly::parseJson(secretRaw->payload);
    CO_ASSERT_EQ(secretRsp["inode"].asString(), secret->stat.id.toHexString());
    CO_ASSERT_EQ(secretRsp["uid"].asInt(), users.alice.uid.toUnderType());
    CO_ASSERT_EQ(secretRsp["gid"].asInt(), kShared.toUnderType());
    CO_ASSERT_EQ(secretRsp["original_owner"].asInt(), users.sender.uid.toUnderType());

    auto link2 = co_await meta.symlink({users.sender, "work/link2", "other"});
    CO_ASSERT_OK(link2);
    auto link2Rsp = co_await json(users.sender,
                                  folly::dynamic::object("name", "link2")("uid", users.alice.uid.toUnderType()),
                                  workId);
    CO_ASSERT_OK(link2Rsp);
    // Symlink itself is transferred, not its target ("other").
    CO_ASSERT_EQ((*link2Rsp)["inode"].asString(), link2->stat.id.toHexString());
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, link2->stat.id)).acl.uid, users.alice.uid);
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, otherId)).acl.uid, users.sender.uid);

    auto dirRsp = co_await json(users.sender,
                                folly::dynamic::object("name", "dir")("uid", users.alice.uid.toUnderType()),
                                workId);
    CO_ASSERT_OK(dirRsp);
    CO_ASSERT_EQ((*dirRsp)["inode"].asString(), dir->stat.id.toHexString());
    CO_ASSERT_EQ((*co_await statOf(meta, users.root, dir->stat.id)).acl.uid, users.alice.uid);

    // Invalid name arguments and non-directory parent.
    for (const char *badName : {"", ".", "..", "a/b", "/abs"}) {
      CO_ASSERT_ERROR(co_await json(users.sender,
                                    folly::dynamic::object("name", badName)("uid", users.alice.uid.toUnderType()),
                                    workId),
                      StatusCode::kInvalidArg);
    }
    CO_ASSERT_ERROR(
        co_await json(users.sender, folly::dynamic::object("name", 123)("uid", users.alice.uid.toUnderType()), workId),
        StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender,
                                  folly::dynamic::object("name", "other")("uid", users.alice.uid.toUnderType()),
                                  std::nullopt),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender,
                                  folly::dynamic::object("inode", int64_t(workId.u64()))("name", "other")(
                                      "uid",
                                      users.alice.uid.toUnderType()),
                                  std::nullopt),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await json(users.sender,
                                  folly::dynamic::object("name", "other")("uid", users.alice.uid.toUnderType()),
                                  otherId),
                    MetaCode::kNotDirectory);
    CO_ASSERT_ERROR(co_await json(users.sender,
                                  folly::dynamic::object("name", "missing")("uid", users.alice.uid.toUnderType()),
                                  workId),
                    MetaCode::kNotFound);
  }());
}

TEST(TestChownTransferSchema, OriginalOwnerCompatibility) {
  // Inodes serialized without the field still decode, and old readers skip it.
  struct LegacyInodeData {
    SERDE_STRUCT_FIELD(type, (std::variant<File, Directory, Symlink>()));
    SERDE_STRUCT_FIELD(acl, Acl());
    SERDE_STRUCT_FIELD(nlink, uint16_t(1));
    SERDE_STRUCT_FIELD(atime, UtcTime());
    SERDE_STRUCT_FIELD(ctime, UtcTime());
    SERDE_STRUCT_FIELD(mtime, UtcTime());
  };
  LegacyInodeData legacy;
  legacy.type = Directory{};
  legacy.acl = Acl(Uid(1), Gid(2), Permission(0755));
  legacy.nlink = 3;
  legacy.mtime = UtcTime::fromMicroseconds(1234567);

  InodeData decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(legacy)));
  EXPECT_TRUE(decoded.isDirectory());
  EXPECT_EQ(decoded.acl.uid, Uid(1));
  EXPECT_EQ(decoded.nlink, 3);
  EXPECT_EQ(decoded.mtime, legacy.mtime);
  EXPECT_FALSE(decoded.originalOwner.has_value());

  decoded.originalOwner = Uid(10);
  LegacyInodeData old;
  ASSERT_OK(serde::deserialize(old, serde::serialize(decoded)));
  EXPECT_EQ(old.acl.uid, Uid(1));
  EXPECT_EQ(old.mtime, legacy.mtime);

  InodeData roundTrip;
  ASSERT_OK(serde::deserialize(roundTrip, serde::serialize(decoded)));
  EXPECT_EQ(roundTrip.originalOwner, std::optional<Uid>(Uid(10)));

  // The field is appended to InodeData's own table, so Inode::id keeps its place for old readers.
  Inode inode(InodeId(0x1234), decoded);
  struct LegacyInode : LegacyInodeData {
    SERDE_STRUCT_FIELD(id, InodeId());
  };
  LegacyInode oldInode;
  ASSERT_OK(serde::deserialize(oldInode, serde::serialize(inode)));
  EXPECT_EQ(oldInode.id, InodeId(0x1234));
  EXPECT_EQ(oldInode.acl.uid, Uid(1));
}

TEST(TestChownTransferSchema, UserAttrCompatibility) {
  struct LegacyUserAttr {
    SERDE_STRUCT_FIELD(name, std::string());
    SERDE_STRUCT_FIELD(token, flat::Token{});
    SERDE_STRUCT_FIELD(gid, Gid());
    SERDE_STRUCT_FIELD(groups, std::vector<Gid>());
    SERDE_STRUCT_FIELD(root, false);
    SERDE_STRUCT_FIELD(tokens, std::vector<flat::TokenAttr>());
    SERDE_STRUCT_FIELD(uid, Uid());
    SERDE_STRUCT_FIELD(admin, false);
  };
  LegacyUserAttr legacy;
  legacy.name = "sender";
  legacy.uid = Uid(10);
  legacy.admin = true;
  flat::UserAttr decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(legacy)));
  EXPECT_EQ(decoded.uid, Uid(10));
  EXPECT_TRUE(decoded.admin);
  EXPECT_TRUE(decoded.capabilities.empty());

  decoded.capabilities = kTransfer;
  LegacyUserAttr old;
  ASSERT_OK(serde::deserialize(old, serde::serialize(decoded)));
  EXPECT_EQ(old.uid, Uid(10));
  EXPECT_TRUE(old.admin);

  flat::UserAttr roundTrip;
  ASSERT_OK(serde::deserialize(roundTrip, serde::serialize(decoded)));
  EXPECT_TRUE(roundTrip.capabilities.has(flat::UserCapabilities::kChownTransfer));
}

TEST(TestChownTransferSchema, UserCapabilitiesNames) {
  for (auto empty : {"", "none"}) {
    auto parsed = flat::UserCapabilities::parse(empty);
    ASSERT_OK(parsed);
    EXPECT_TRUE(parsed->empty());
  }
  EXPECT_EQ(flat::UserCapabilities().toString(), "none");

  auto parsed = flat::UserCapabilities::parse("chown-transfer");
  ASSERT_OK(parsed);
  EXPECT_EQ(*parsed, kTransfer);
  EXPECT_EQ(parsed->toString(), "chown-transfer");

  // Bits of newer versions survive a readable round trip.
  flat::UserCapabilities future(flat::UserCapabilities::kChownTransfer | (1ull << 40));
  EXPECT_EQ(future.toString(), "chown-transfer,0x10000000000");
  auto reparsed = flat::UserCapabilities::parse(future.toString());
  ASSERT_OK(reparsed);
  EXPECT_EQ(*reparsed, future);
  auto json = serde::toJsonString(future);
  flat::UserCapabilities fromJson;
  ASSERT_OK(serde::fromJsonString(fromJson, json));
  EXPECT_EQ(fromJson, future);

  for (auto invalid : {"chown", "chown-transfer,", ",chown-transfer", "0xzz", "none,chown-transfer"}) {
    EXPECT_FALSE(flat::UserCapabilities::parse(invalid).hasValue()) << invalid;
  }
}

}  // namespace
}  // namespace hf3fs::meta::server
