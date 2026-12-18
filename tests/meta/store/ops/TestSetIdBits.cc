#include <fcntl.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "common/utils/Coroutine.h"
#include "core/user/UserStore.h"
#include "core/user_token/UserToken.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

// Linux semantics of the set-user-ID / set-group-ID bits, enforced by meta for clients that bypass the kernel VFS.
namespace hf3fs::meta::server {
namespace {

const Gid kShared(5000);

template <typename KV>
class TestSetIdBits : public MetaTestBase<KV> {
 protected:
  // Group rules need groups from the user store, so those tests authenticate registered users: uid 1 is not a
  // member of kShared, uid 2 has it as a supplementary group.
  struct Users {
    flat::UserInfo root, outsider, member;
  };

  CoTask<Users> addUsers() {
    Users users;
    auto txn = this->kvEngine()->createReadWriteTransaction();
    core::UserStore store;
    auto add = [&](Uid uid, const char *name, std::vector<Gid> groups, bool root) -> CoTask<flat::UserInfo> {
      auto attr = co_await store.addUser(*txn, uid, name, std::move(groups), root);
      EXPECT_TRUE(attr.hasValue());
      co_return flat::UserInfo(attr->uid, attr->gid, attr->token);
    };
    users.root = co_await add(Uid(0), "root", {}, true);
    users.outsider = co_await add(Uid(1), "outsider", {}, false);
    users.member = co_await add(Uid(2), "member", {kShared}, false);
    EXPECT_TRUE((co_await txn->commit()).hasValue());
    co_return users;
  }
};

// RealCacheFDB warms its cache with an unauthenticated stat, which the authenticated tests reject. The rules under
// test do not depend on the read cache.
using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestSetIdBits, KVTypes);

MockCluster::Config authenticated() {
  MockCluster::Config config;
  config.mock_meta().set_authenticate(true);
  return config;
}

CoTryTask<uint32_t> permOf(MetaOperator &meta, const flat::UserInfo &root, const std::string &path) {
  auto res = co_await meta.stat({root, path, AtFlags()});
  CO_RETURN_ON_ERROR(res);
  co_return res->stat.acl.perm.toUnderType();
}

CoTryTask<SetAttrRsp> setMode(MetaOperator &meta, const flat::UserInfo &user, const std::string &path, uint32_t perm) {
  co_return co_await meta.setAttr(
      SetAttrReq::setPermission(user, path, AtFlags(), std::nullopt, std::nullopt, Permission(perm)));
}

// A root-owned set-group-ID directory group-owned by kShared and writable by everyone.
CoTask<void> makeSharedDir(MetaOperator &meta, const flat::UserInfo &root) {
  CO_ASSERT_OK(co_await meta.mkdirs({root, "shared", Permission(S_ISGID | 0777), false}));
  CO_ASSERT_OK(
      co_await meta.setAttr(SetAttrReq::setPermission(root, "shared", AtFlags(), std::nullopt, kShared, std::nullopt)));
}

TYPED_TEST(TestSetIdBits, CreateInSetGidDirectory) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeSharedDir(meta, users.root);

    auto create = [&](const flat::UserInfo &user, const char *name, uint32_t perm) -> CoTryTask<Inode> {
      auto res = co_await meta.create({user, std::string("shared/") + name, {}, O_RDONLY, Permission(perm)});
      CO_RETURN_ON_ERROR(res);
      co_return res->stat;
    };

    // A non-member gets the directory's group but not its set-group-ID privilege.
    auto outsider = co_await create(users.outsider, "outsider", S_ISGID | 0755);
    CO_ASSERT_OK(outsider);
    CO_ASSERT_EQ(outsider->acl.gid, kShared);
    CO_ASSERT_EQ(outsider->acl.perm.toUnderType(), 0755u);

    // Without group execute the bit grants nothing and is kept.
    auto noExec = co_await create(users.outsider, "no-exec", S_ISGID | 0644);
    CO_ASSERT_OK(noExec);
    CO_ASSERT_EQ(noExec->acl.perm.toUnderType(), uint32_t(S_ISGID | 0644));

    // Members and root keep it.
    auto member = co_await create(users.member, "member", S_ISGID | 0755);
    CO_ASSERT_OK(member);
    CO_ASSERT_EQ(member->acl.perm.toUnderType(), uint32_t(S_ISGID | 0755));
    auto root = co_await create(users.root, "root", S_ISGID | 0755);
    CO_ASSERT_OK(root);
    CO_ASSERT_EQ(root->acl.perm.toUnderType(), uint32_t(S_ISGID | 0755));

    // Directories always inherit the bit.
    auto dir = co_await meta.mkdirs({users.outsider, "shared/dir", Permission(0755), false});
    CO_ASSERT_OK(dir);
    CO_ASSERT_TRUE(dir->stat.acl.perm & S_ISGID);
  }());
}

TYPED_TEST(TestSetIdBits, ChmodByOwnerOutsideGroup) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();
    co_await makeSharedDir(meta, users.root);

    // The owner may chmod, but not grant itself a group it is not in: S_ISGID is silently dropped.
    CO_ASSERT_OK(co_await meta.create({users.outsider, "shared/outsider", {}, O_RDONLY, Permission(0755)}));
    CO_ASSERT_OK(co_await setMode(meta, users.outsider, "shared/outsider", S_ISGID | S_ISUID | 0755));
    CO_ASSERT_EQ(*co_await permOf(meta, users.root, "shared/outsider"), uint32_t(S_ISUID | 0755));
    // Directories follow the same rule.
    CO_ASSERT_OK(co_await meta.mkdirs({users.outsider, "shared/outsider-dir", Permission(0755), false}));
    CO_ASSERT_OK(co_await setMode(meta, users.outsider, "shared/outsider-dir", S_ISGID | 0755));
    CO_ASSERT_EQ(*co_await permOf(meta, users.root, "shared/outsider-dir"), 0755u);

    // A member keeps it.
    CO_ASSERT_OK(co_await meta.create({users.member, "shared/member", {}, O_RDONLY, Permission(0755)}));
    CO_ASSERT_OK(co_await setMode(meta, users.member, "shared/member", S_ISGID | 0755));
    CO_ASSERT_EQ(*co_await permOf(meta, users.root, "shared/member"), uint32_t(S_ISGID | 0755));

    // Root may set it on any file, and a non-owner re-sending the unchanged mode leaves it alone.
    CO_ASSERT_OK(co_await setMode(meta, users.root, "shared/outsider", S_ISGID | 0755));
    CO_ASSERT_EQ(*co_await permOf(meta, users.root, "shared/outsider"), uint32_t(S_ISGID | 0755));
    CO_ASSERT_OK(co_await meta.create({users.root, "shared/root", {}, O_RDONLY, Permission(S_ISGID | 0755)}));
    CO_ASSERT_OK(co_await setMode(meta, users.outsider, "shared/root", S_ISGID | 0755));
    CO_ASSERT_EQ(*co_await permOf(meta, users.root, "shared/root"), uint32_t(S_ISGID | 0755));
  }());
}

TYPED_TEST(TestSetIdBits, GroupRulesNeedTrustedGroups) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Without authentication the caller's groups are unknown (FUSE sends none), so the mode is kept.
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    co_await makeSharedDir(meta, SUPER_USER);
    const flat::UserInfo user(Uid(1), Gid(1), "");

    auto file = co_await meta.create({user, "shared/file", {}, O_RDONLY, Permission(S_ISGID | 0755)});
    CO_ASSERT_OK(file);
    CO_ASSERT_EQ(file->stat.acl.perm.toUnderType(), uint32_t(S_ISGID | 0755));
    CO_ASSERT_OK(co_await setMode(meta, user, "shared/file", S_ISGID | 0750));
    CO_ASSERT_EQ(*co_await permOf(meta, SUPER_USER, "shared/file"), uint32_t(S_ISGID | 0750));
  }());
}

TYPED_TEST(TestSetIdBits, ChownDropsPrivileges) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    const flat::UserInfo owner(Uid(1), Gid(1), ""), other(Uid(2), Gid(2), "");

    auto chown = [&](const flat::UserInfo &user,
                     std::optional<Uid> uid,
                     std::optional<Gid> gid,
                     std::optional<Permission> perm = std::nullopt) -> CoTryTask<SetAttrRsp> {
      co_return co_await meta.setAttr(SetAttrReq::setPermission(user, "file", AtFlags(), uid, gid, perm));
    };
    auto perm = [&]() -> CoTask<uint32_t> { co_return *co_await permOf(meta, SUPER_USER, "file"); };

    // Even root's chown drops set-user-ID and executable set-group-ID, but not the sticky bit.
    CO_ASSERT_OK(
        co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, Permission(S_ISUID | S_ISGID | S_ISVTX | 0755)}));
    CO_ASSERT_OK(co_await chown(SUPER_USER, owner.uid, std::nullopt));
    CO_ASSERT_EQ(co_await perm(), uint32_t(S_ISVTX | 0755));

    // As does an unchanged chown by the owner, while one by another user has no effect.
    CO_ASSERT_OK(co_await setMode(meta, SUPER_USER, "file", S_ISUID | 0755));
    CO_ASSERT_OK(co_await chown(other, owner.uid, std::nullopt));
    CO_ASSERT_EQ(co_await perm(), uint32_t(S_ISUID | 0755));
    CO_ASSERT_OK(co_await chown(owner, owner.uid, std::nullopt));
    CO_ASSERT_EQ(co_await perm(), 0755u);

    // The owner's chgrp to its own group as well; set-group-ID without group execute is kept.
    CO_ASSERT_OK(co_await setMode(meta, SUPER_USER, "file", S_ISUID | S_ISGID | 0745));
    CO_ASSERT_OK(co_await chown(owner, std::nullopt, owner.gid));
    CO_ASSERT_EQ(co_await perm(), uint32_t(S_ISGID | 0745));

    // A mode in the same request is applied after the chown.
    CO_ASSERT_OK(co_await chown(SUPER_USER, Uid(0), Gid(0), Permission(S_ISUID | 0755)));
    CO_ASSERT_EQ(co_await perm(), uint32_t(S_ISUID | 0755));

    // Directories keep their bits.
    CO_ASSERT_OK(co_await meta.mkdirs({SUPER_USER, "dir", Permission(S_ISGID | 0775), false}));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, "dir", AtFlags(), std::nullopt, kShared, std::nullopt)));
    CO_ASSERT_EQ(*co_await permOf(meta, SUPER_USER, "dir"), uint32_t(S_ISGID | 0775));
  }());
}

TYPED_TEST(TestSetIdBits, WritableOpenDropsPrivileges) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    const flat::UserInfo owner(Uid(1), Gid(1), ""), other(Uid(2), Gid(2), "");
    const uint32_t privileged = S_ISUID | S_ISGID | 0777;

    auto open = [&](const flat::UserInfo &user, int flags) -> CoTryTask<OpenRsp> {
      co_return co_await meta.open({user, "file", MetaTestHelper::randomSession(), OpenFlags(flags)});
    };
    auto perm = [&]() -> CoTask<uint32_t> { co_return *co_await permOf(meta, SUPER_USER, "file"); };

    // A file owned by `owner`, group-owned by root.
    CO_ASSERT_OK(co_await meta.create({SUPER_USER, "file", {}, O_RDONLY, Permission(0777)}));
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setPermission(SUPER_USER, "file", AtFlags(), owner.uid, std::nullopt, std::nullopt)));

    // A read-only open and root's writable open keep the bits.
    CO_ASSERT_OK(co_await setMode(meta, SUPER_USER, "file", privileged));
    CO_ASSERT_OK(co_await meta.open({owner, "file", {}, O_RDONLY}));
    CO_ASSERT_OK(co_await open(SUPER_USER, O_RDWR));
    CO_ASSERT_EQ(co_await perm(), privileged);

    // The owner is not exempt.
    CO_ASSERT_OK(co_await open(owner, O_WRONLY));
    CO_ASSERT_EQ(co_await perm(), 0777u);

    // Nor is anyone else; the sticky bit and set-group-ID without group execute are kept.
    CO_ASSERT_OK(co_await setMode(meta, SUPER_USER, "file", privileged));
    CO_ASSERT_OK(co_await open(other, O_RDWR));
    CO_ASSERT_EQ(co_await perm(), 0777u);
    CO_ASSERT_OK(co_await setMode(meta, SUPER_USER, "file", S_ISUID | S_ISGID | S_ISVTX | 0767));
    CO_ASSERT_OK(co_await open(other, O_RDWR));
    CO_ASSERT_EQ(co_await perm(), uint32_t(S_ISGID | S_ISVTX | 0767));

    // So does opening an existing file through create.
    CO_ASSERT_OK(co_await setMode(meta, SUPER_USER, "file", privileged));
    CO_ASSERT_OK(co_await meta.create({other, "file", MetaTestHelper::randomSession(), O_RDWR, Permission(0644)}));
    CO_ASSERT_EQ(co_await perm(), 0777u);
  }());
}

TYPED_TEST(TestSetIdBits, TruncateDropsPrivileges) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Truncate checks write permission with the caller's groups, loaded by authentication.
    auto config = authenticated();
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    auto users = co_await this->addUsers();

    // Writable by the kShared group only, which `member` joins through a supplementary group.
    // The mode goes with the chgrp, which would otherwise drop the bits.
    auto created = co_await meta.create({users.root, "file", {}, O_RDONLY, Permission(0770)});
    CO_ASSERT_OK(created);
    CO_ASSERT_OK(co_await meta.setAttr(SetAttrReq::setPermission(users.root,
                                                                 "file",
                                                                 AtFlags(),
                                                                 std::nullopt,
                                                                 kShared,
                                                                 Permission(S_ISUID | S_ISGID | 0770))));
    auto truncate = [&](flat::UserInfo user) -> CoTryTask<SyncRsp> {
      auto req = SyncReq(std::move(user), created->stat.id, true, std::nullopt, std::nullopt, true /* truncated */);
      req.clientFeatures = kSupportedClientFeatures;
      co_return co_await meta.sync(req);
    };
    auto stat = [&]() -> CoTask<Inode> { co_return (co_await meta.stat({users.root, "file", AtFlags()}))->stat; };

    // An unauthenticated or read-only truncate is rejected; neither root nor a caller without write permission drops
    // the bits.
    CO_ASSERT_ERROR(co_await truncate(flat::UserInfo(users.member.uid, users.member.gid, "")),
                    StatusCode::kAuthenticationFail);
    auto readonly = core::deriveReadonlyToken(users.member.token);
    CO_ASSERT_OK(readonly);
    CO_ASSERT_ERROR(co_await truncate(flat::UserInfo(users.member.uid, users.member.gid, *readonly)),
                    StatusCode::kReadOnlyMode);
    CO_ASSERT_OK(co_await truncate(users.root));
    CO_ASSERT_OK(co_await truncate(users.outsider));
    auto before = co_await stat();
    CO_ASSERT_EQ(before.acl.perm.toUnderType(), uint32_t(S_ISUID | S_ISGID | 0770));

    CO_ASSERT_OK(co_await truncate(users.member));
    auto after = co_await stat();
    CO_ASSERT_EQ(after.acl.perm.toUnderType(), 0770u);
    CO_ASSERT_GT(after.ctime, before.ctime);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
