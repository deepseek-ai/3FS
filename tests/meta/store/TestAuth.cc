#include <algorithm>
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <folly/Random.h>
#include <folly/Synchronized.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/coro/Task.h>
#include <folly/futures/Barrier.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest.h>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "core/user/UserStore.h"
#include "core/user_token/UserToken.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"
#include "gtest/gtest.h"
#include "meta/components/SessionManager.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MetaTestBase.h"

namespace hf3fs::meta::server {
namespace {

template <typename KV>
class TestAuth : public MetaTestBase<KV> {};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestAuth, KVTypes);

TYPED_TEST(TestAuth, Basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_authenticate(true);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    flat::Uid rootId(0), sudoerId(1), aliceId(2), bobId(3);
    UserAttr root, sudoer, alice, bob;
    READ_WRITE_TRANSACTION_OK({
      core::UserStore userStore;
      root = (co_await userStore.addUser(*txn, rootId, "root", {}, true)).value();
      sudoer = (co_await userStore.addUser(*txn, sudoerId, "sudoer", {flat::Gid(2), flat::Gid(1001)}, true)).value();
      alice = (co_await userStore.addUser(*txn, aliceId, "alice", {flat::Gid(1001)}, false)).value();
      bob = (co_await userStore.addUser(*txn, bobId, "bob", {}, false)).value();
    });

    std::vector<std::pair<UserInfo, UserInfo>> succ{
        // root & sudoer can auth with any uid that exists
        {{rootId, root.gid, root.token}, {rootId, root.gid, root.groups, root.token}},
        {{sudoerId, sudoer.gid, root.token}, {sudoerId, sudoer.gid, sudoer.groups, root.token}},
        {{aliceId, alice.gid, root.token}, {aliceId, alice.gid, alice.groups, root.token}},
        {{aliceId, bob.gid, root.token}, {aliceId, bob.gid, alice.groups, root.token}},
        {{rootId, root.gid, sudoer.token}, {rootId, root.gid, root.groups, sudoer.token}},
        {{sudoerId, sudoer.gid, sudoer.token}, {sudoerId, sudoer.gid, sudoer.groups, sudoer.token}},
        {{aliceId, alice.gid, sudoer.token}, {aliceId, alice.gid, alice.groups, sudoer.token}},
        {{aliceId, bob.gid, sudoer.token}, {aliceId, bob.gid, alice.groups, sudoer.token}},
        // other user can only auth with self uid and gid
        {{aliceId, alice.gid, alice.token}, {aliceId, alice.gid, alice.groups, alice.token}},
        {{bobId, bob.gid, bob.token}, {bobId, bob.gid, bob.groups, bob.token}},
    };
    for (auto [req, expected] : succ) {
      auto result = co_await meta.authenticate(AuthReq(req));
      CO_ASSERT_OK(result);
      const auto &actual = result->user;
      CO_ASSERT_EQ(actual, expected) << fmt::format("{} vs {}; ", actual, expected)
                                     << fmt::format("{} vs {}",
                                                    fmt::join(actual.groups.begin(), actual.groups.end(), ","),
                                                    fmt::join(expected.groups.begin(), expected.groups.end(), ","));
    }

    std::vector<UserInfo> fail{// don't allow unknown uid
                               {flat::Uid(999), flat::Gid(0), root.token},
                               {flat::Uid(1024), flat::Gid(0), root.token},
                               // other user can only auth with self uid and gid
                               {aliceId, bob.gid, alice.token},
                               {bobId, alice.gid, alice.token},
                               {bobId, alice.gid, bob.token},
                               {aliceId, bob.gid, bob.token},
                               // invalid token
                               {aliceId, alice.gid, ""}};
    for (const auto &req : fail) {
      fmt::print("{}\n", req);
      auto result = co_await meta.authenticate(AuthReq(req));
      CO_ASSERT_ERROR(result, StatusCode::kAuthenticationFail);
    }
  }());
}

TYPED_TEST(TestAuth, RootTokenAllowsUnregisteredIdentity) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_authenticate(true);
    CO_ASSERT_FALSE(config.mock_meta().authenticate_allow_any_uid());
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();
    UserAttr root, sudoer, ordinary, admin;
    READ_WRITE_TRANSACTION_OK({
      core::UserStore store;
      root = (co_await store.addUser(*txn, Uid(0), "root", {Gid(10)}, true)).value();
      sudoer = (co_await store.addUser(*txn, Uid(1), "sudoer", {Gid(11)}, true)).value();
      ordinary = (co_await store.addUser(*txn, Uid(2), "ordinary", {Gid(12)}, false)).value();
      admin = (co_await store.addUser(*txn, Uid(3), "admin", {Gid(13)}, false, true)).value();
    });
    UserInfo rootUser(root.uid, root.gid, root.token);
    UserInfo arbitrary(Uid(123456), Gid(654321), {Gid(987654)}, root.token);
    // Accepted root requests retain the same identity as authentication-disabled mode.
    CO_ASSERT_TRUE(config.mock_meta().set_authenticate(false));
    auto unauthenticated = co_await meta.authenticate(AuthReq(arbitrary));
    CO_ASSERT_OK(unauthenticated);
    CO_ASSERT_EQ(unauthenticated->user, arbitrary);
    CO_ASSERT_TRUE(config.mock_meta().set_authenticate(true));
    // The default path still requires registration, even with a privileged token.
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(arbitrary)), StatusCode::kAuthenticationFail);
    auto adminIdentity = arbitrary;
    adminIdentity.token = admin.token;
    CO_ASSERT_FALSE(admin.root);
    CO_ASSERT_TRUE(admin.admin);
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(adminIdentity)), StatusCode::kAuthenticationFail);
    CO_ASSERT_TRUE(config.mock_meta().set_authenticate_allow_any_uid(true));
    auto authenticated = co_await meta.authenticate(AuthReq(arbitrary));
    CO_ASSERT_OK(authenticated);
    CO_ASSERT_EQ(authenticated->user, unauthenticated->user);
    CO_ASSERT_FALSE(authenticated->user.readonly);

    auto ownIdentity = arbitrary;
    ownIdentity.uid = root.uid;
    ownIdentity.gid = root.gid;
    auto ownAuth = co_await meta.authenticate(AuthReq(ownIdentity));
    CO_ASSERT_OK(ownAuth);
    CO_ASSERT_EQ(ownAuth->user.groups, ownIdentity.groups);
    ownIdentity.groups.clear();
    ownAuth = co_await meta.authenticate(AuthReq(ownIdentity));
    CO_ASSERT_OK(ownAuth);
    CO_ASSERT_TRUE(ownAuth->user.groups.empty());

    // Admin-only tokens cannot become root, another registered user, or an unknown user.
    for (auto uid : {root.uid, ordinary.uid, arbitrary.uid}) {
      auto claimed = adminIdentity;
      claimed.uid = uid;
      claimed.gid = Gid(uid.toUnderType());
      CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(claimed)), StatusCode::kAuthenticationFail);
    }
    UserInfo adminSelf(admin.uid, admin.gid, {Gid(987654)}, admin.token);
    authenticated = co_await meta.authenticate(AuthReq(adminSelf));
    CO_ASSERT_OK(authenticated);
    CO_ASSERT_EQ(authenticated->user.groups, admin.groups);

    // Privilege comes from the token owner's root flag, not its numeric UID.
    auto delegated = arbitrary;
    delegated.token = sudoer.token;
    CO_ASSERT_OK(co_await meta.authenticate(AuthReq(delegated)));
    delegated.uid = Uid(0);
    CO_ASSERT_OK(co_await meta.authenticate(AuthReq(delegated)));
    auto invalid = arbitrary;
    invalid.token = core::encodeUserToken(root.uid.toUnderType());
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(invalid)), StatusCode::kAuthenticationFail);
    invalid.token = "";
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(invalid)), StatusCode::kAuthenticationFail);
    invalid.token = ordinary.token;
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(invalid)), StatusCode::kAuthenticationFail);
    invalid.uid = ordinary.uid;
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(invalid)), StatusCode::kAuthenticationFail);
    invalid.gid = ordinary.gid;
    authenticated = co_await meta.authenticate(AuthReq(invalid));
    CO_ASSERT_OK(authenticated);
    CO_ASSERT_EQ(authenticated->user.groups, ordinary.groups);

    // Operations use the supplied UID/GID and normal inode permissions.
    CO_ASSERT_OK(co_await meta.mkdirs(MkdirsReq(rootUser, Path("public"), p777, false)));
    auto created = co_await meta.mkdirs(MkdirsReq(arbitrary, Path("public/owned"), p700, false));
    CO_ASSERT_OK(created);
    CO_ASSERT_EQ(created->stat.acl.uid, arbitrary.uid);
    CO_ASSERT_EQ(created->stat.acl.gid, arbitrary.gid);
    CO_ASSERT_ERROR(co_await meta.mkdirs(MkdirsReq(arbitrary, Path("not-root"), p755, false)), MetaCode::kNoPermission);

    for (const auto &token : {root.token, admin.token}) {
      auto roToken = core::deriveReadonlyToken(token);
      CO_ASSERT_OK(roToken);
      auto roUser = arbitrary;
      roUser.token = *roToken;
      if (token == admin.token) {
        CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(roUser)), StatusCode::kAuthenticationFail);
        roUser.uid = admin.uid;
        roUser.gid = admin.gid;
      }
      authenticated = co_await meta.authenticate(AuthReq(roUser));
      CO_ASSERT_OK(authenticated);
      CO_ASSERT_TRUE(authenticated->user.readonly);
      CO_ASSERT_OK(co_await meta.stat(StatReq(roUser, Path("public"), AtFlags())));
      CO_ASSERT_ERROR(co_await meta.mkdirs(MkdirsReq(roUser, Path("public/readonly"), p755, false)),
                      StatusCode::kReadOnlyMode);
    }

    // Hot disable restores registered-user lookup for root; admin-only rules stay unchanged.
    CO_ASSERT_TRUE(config.mock_meta().set_authenticate_allow_any_uid(false));
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(adminIdentity)), StatusCode::kAuthenticationFail);
    adminIdentity.uid = admin.uid;
    adminIdentity.gid = admin.gid;
    authenticated = co_await meta.authenticate(AuthReq(adminIdentity));
    CO_ASSERT_OK(authenticated);
    CO_ASSERT_EQ(authenticated->user.groups, admin.groups);
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(arbitrary)), StatusCode::kAuthenticationFail);
    arbitrary.uid = ordinary.uid;
    authenticated = co_await meta.authenticate(AuthReq(arbitrary));
    CO_ASSERT_OK(authenticated);
    CO_ASSERT_EQ(authenticated->user.groups, ordinary.groups);
  }());
}

TYPED_TEST(TestAuth, ReadonlyToken) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MockCluster::Config config;
    config.mock_meta().set_authenticate(true);
    auto cluster = this->createMockCluster(config);
    auto &meta = cluster.meta().getOperator();

    flat::Uid uid(0);
    UserAttr attr;
    READ_WRITE_TRANSACTION_OK({
      core::UserStore userStore;
      // Use the root user (uid 0) so it can mkdir under the root inode (uid 0, gid 0,
      // 0755); the point of the test is the rw vs. derived-ro token semantics, not ACL.
      attr = (co_await userStore.addUser(*txn, uid, "root", {}, true)).value();
    });

    auto roToken = core::deriveReadonlyToken(attr.token);
    CO_ASSERT_OK(roToken);
    UserInfo rwUser(uid, attr.gid, attr.token);
    UserInfo roUser(uid, attr.gid, *roToken);

    // both tokens authenticate
    CO_ASSERT_OK(co_await meta.authenticate(AuthReq(rwUser)));
    CO_ASSERT_OK(co_await meta.authenticate(AuthReq(roUser)));

    // rw token can write
    CO_ASSERT_OK(co_await meta.mkdirs(MkdirsReq(rwUser, Path("rw-dir"), p755, false)));
    auto session = MetaTestHelper::randomSession();
    CO_ASSERT_OK(co_await meta.create(CreateReq(rwUser, Path("rw-dir/file"), session, O_RDWR, p644)));

    // ro token can read
    CO_ASSERT_OK(co_await meta.stat(StatReq(roUser, Path("rw-dir"), AtFlags(AT_SYMLINK_FOLLOW))));
    CO_ASSERT_OK(co_await meta.list(ListReq(roUser, Path("rw-dir"))));
    CO_ASSERT_OK(co_await meta.open(OpenReq(roUser, Path("rw-dir/file"), {}, O_RDONLY)));

    // ro token cannot write
    CO_ASSERT_ERROR(co_await meta.mkdirs(MkdirsReq(roUser, Path("ro-dir"), p755, false)), StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(co_await meta.create(CreateReq(roUser, Path("ro-file"), session, O_RDWR, p644)),
                    StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(co_await meta.open(OpenReq(roUser, Path("rw-dir/file"), session, O_WRONLY)),
                    StatusCode::kReadOnlyMode);
    CO_ASSERT_ERROR(co_await meta.remove(RemoveReq(roUser, Path("rw-dir/file"), AtFlags(0), false)),
                    StatusCode::kReadOnlyMode);

    // an ro token forged from a non-issued rw token fails authentication
    auto forged = core::deriveReadonlyToken(core::encodeUserToken(uid.toUnderType()));
    CO_ASSERT_OK(forged);
    CO_ASSERT_ERROR(co_await meta.authenticate(AuthReq(UserInfo(uid, attr.gid, *forged))),
                    StatusCode::kAuthenticationFail);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
