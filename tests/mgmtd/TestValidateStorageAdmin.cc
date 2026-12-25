#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <limits>

#include "common/kv/KeyPrefix.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/SerDeser.h"
#include "core/user/UserStore.h"
#include "core/user_token/UserToken.h"
#include "fbs/mgmtd/NodeConversion.h"
#include "fdb/HybridKvEngine.h"
#include "mgmtd/ops/ValidateStorageAdminOperation.h"
#include "mgmtd/service/MgmtdConfig.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {
// Makes the first `failuresLeft_` record reads fail with a retryable transaction error, so the
// operation's retry/deadline behavior can be tested deterministically.
class InjectedFailuresTransaction : public kv::MemTransaction {
 public:
  InjectedFailuresTransaction(kv::mem::MemKV &mem, size_t &failuresLeft, CancellationSource *blockedRead)
      : MemTransaction(mem),
        failuresLeft_(failuresLeft),
        blockedRead_(blockedRead) {}

  CoTryTask<std::optional<String>> get(std::string_view key) override {
    CO_RETURN_ON_ERROR(co_await injectReadFailure());
    co_return co_await MemTransaction::get(key);
  }

  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    CO_RETURN_ON_ERROR(co_await injectReadFailure());
    co_return co_await MemTransaction::snapshotGet(key);
  }

  CoTryTask<void> cancel() override {
    if (blockedRead_) blockedRead_->requestCancellation();
    co_return co_await MemTransaction::cancel();
  }

 private:
  CoTryTask<void> injectReadFailure() {
    if (blockedRead_) {
      // Model an FDB read that ignores caller cancellation. The fallback keeps a broken test bounded.
      co_await folly::coro::co_withCancellation(blockedRead_->getToken(), folly::coro::sleepReturnEarlyOnCancel(1_s));
      co_return makeError(TransactionCode::kCanceled);
    }
    if (failuresLeft_ > 0) {
      --failuresLeft_;
      co_return makeError(TransactionCode::kRetryable, "Injected transient read failure");
    }
    co_return Void{};
  }

  size_t &failuresLeft_;
  CancellationSource *blockedRead_;
};

class InjectedFailuresMemKVEngine : public kv::MemKVEngine {
 public:
  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return std::make_unique<InjectedFailuresTransaction>(getKV(), failuresLeft_, blockedRead_);
  }

  size_t failuresLeft_ = 0;
  CancellationSource *blockedRead_ = nullptr;
};

class ValidateStorageAdminTest : public ::testing::Test {
 protected:
  ValidateStorageAdminTest() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(1);
    info.clusterId = "auth-test";
    env_->setAppInfo(info);
    env_->setKvEngine(engine_);
    state_ = std::make_unique<MgmtdState>(env_, config_);
  }

  CoTryTask<void> addUser(flat::Uid uid, bool admin, const String &token) {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await users_.addUser(*txn, uid, "test", {}, false, admin, token));
    co_return co_await txn->commit();
  }

  CoTryTask<void> saveUser(const flat::UserAttr &user) {
    String key;
    Serializer serializer(key);
    serializer.put(kv::KeyPrefix::User);
    serializer.put(user.uid.toUnderType());
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await txn->set(key, serde::serialize(user)));
    co_return co_await txn->commit();
  }

  auto validate(String token, String cluster = "auth-test") {
    // Claimed UID/GID must not replace the authenticated token owner.
    ValidateStorageAdminOperation operation(
        ValidateStorageAdminReq::create(std::move(cluster), flat::UserInfo(flat::Uid(999), flat::Gid(999), token)));
    return folly::coro::blockingWait(operation.handle(*state_));
  }

  MgmtdConfig config_;
  std::shared_ptr<core::ServerEnv> env_ = std::make_shared<core::ServerEnv>();
  std::shared_ptr<kv::HybridKvEngine> engine_ = kv::HybridKvEngine::fromMem();
  core::UserStore users_;
  std::unique_ptr<MgmtdState> state_;
};

TEST_F(ValidateStorageAdminTest, StrictTokenChecksWithoutAuthenticateOrPrimary) {
  ASSERT_FALSE(config_.authenticate());
  const auto adminToken = core::encodeUserToken(42, 1);
  const auto normalToken = core::encodeUserToken(43, 1);
  ASSERT_OK(folly::coro::blockingWait(addUser(flat::Uid(42), true, adminToken)));
  ASSERT_OK(folly::coro::blockingWait(addUser(flat::Uid(43), false, normalToken)));

  auto success = validate(adminToken);
  ASSERT_OK(success);
  ASSERT_EQ(success->uid, flat::Uid(42));
  ASSERT_ERROR(validate(""), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(validate("invalid"), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(validate(core::encodeUserToken(42, 2)), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(validate(core::encodeUserToken(44, 1)), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(validate(normalToken), MgmtdCode::kNotAdmin);
  auto readonly = core::deriveReadonlyToken(adminToken);
  ASSERT_OK(readonly);
  ASSERT_ERROR(validate(*readonly), MgmtdCode::kNotAdmin);
  ASSERT_ERROR(validate(adminToken, "wrong-cluster"), MgmtdCode::kClusterIdMismatch);
  config_.set_authenticate(true);
  ASSERT_OK(validate(adminToken));
  ASSERT_ERROR(validate(""), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(validate(*readonly), MgmtdCode::kNotAdmin);
}

TEST_F(ValidateStorageAdminTest, CoreConfirmsRegisteredNodeOnFollower) {
  const auto address = net::Address::fromString("10.0.1.5:9600");
  flat::PersistentNodeInfo node;
  node.nodeId = flat::NodeId(6);
  node.type = flat::NodeType::GC_WORKER;
  node.serviceGroups = {flat::ServiceGroupInfo({"Core"}, {address})};
  auto txn = engine_->createReadWriteTransaction();
  ASSERT_OK(folly::coro::blockingWait(state_->store_.storeNodeInfo(*txn, node)));
  ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  ASSERT_FALSE(state_->loadLease()->lease.has_value());
  ASSERT_FALSE(state_->loadData()->routingInfo.nodeMap().contains(node.nodeId));

  auto authorize = [&] { return folly::coro::blockingWait(authorizeConfigUpdate(*state_, address.ip, {}, 1_s)); };
  auto match = authorize();
  ASSERT_OK(match);
  ASSERT_EQ(*match, core::ConfigAdminAuth::Identity(node.nodeId));
  ASSERT_ERROR(validate(""), StatusCode::kAuthenticationFail);

  // A former primary may still have a local routing entry after the node is unregistered.
  state_->rcuUpdateData(
      [&](MgmtdData &data) { data.routingInfo.mutableNodeMap()[node.nodeId].base() = flat::toNode(node); });
  txn = engine_->createReadWriteTransaction();
  ASSERT_OK(folly::coro::blockingWait(state_->store_.clearNodeInfo(*txn, node.nodeId)));
  ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  ASSERT_ERROR(authorize(), StatusCode::kAuthenticationFail);
}

TEST_F(ValidateStorageAdminTest, CoreFallsBackToTokenWhenNodeRegistryReadFails) {
  const auto adminToken = core::encodeUserToken(42, 1);
  ASSERT_OK(folly::coro::blockingWait(addUser(flat::Uid(42), true, adminToken)));
  // A malformed node key makes loadAllNodes fail; the user record is readable.
  auto txn = engine_->createReadWriteTransaction();
  ASSERT_OK(folly::coro::blockingWait(txn->set(String(kv::toStr(kv::KeyPrefix::NodeTable)) + "malformed", "")));
  ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  auto read = engine_->createReadonlyTransaction();
  ASSERT_FALSE(folly::coro::blockingWait(state_->store_.loadAllNodes(*read)));

  const auto ip = net::Address::fromString("10.0.1.5:9600").ip;
  ASSERT_ERROR(folly::coro::blockingWait(authorizeConfigUpdate(*state_, ip, {}, 1_s)), StatusCode::kAuthenticationFail);
  const flat::UserInfo user(flat::Uid(999), flat::Gid(999), adminToken);
  auto verified = folly::coro::blockingWait(authorizeConfigUpdate(*state_, ip, user, 1_s));
  ASSERT_OK(verified);
  ASSERT_EQ(*verified, core::ConfigAdminAuth::Identity(flat::Uid(42)));
}

TEST_F(ValidateStorageAdminTest, TokenExpiryAndNegativeCacheAreCheckedAgainstCurrentRecord) {
  const auto expired = core::encodeUserToken(42, 1);
  const auto active = core::encodeUserToken(42, 2);
  ASSERT_ERROR(folly::coro::blockingWait(state_->userStore_.getUser(expired)), StatusCode::kAuthenticationFail);
  flat::UserAttr user;
  user.uid = flat::Uid(42);
  user.admin = true;
  user.tokens.push_back(flat::TokenAttr{flat::Token{expired}, UtcTime::fromMicroseconds(1)});
  user.tokens.push_back(flat::TokenAttr{flat::Token{active}, UtcTime::now() + 1_h});
  ASSERT_OK(folly::coro::blockingWait(saveUser(user)));
  ASSERT_ERROR(validate(expired), StatusCode::kAuthenticationFail);
  ASSERT_OK(validate(active));
  auto expiredReadonly = core::deriveReadonlyToken(expired);
  auto activeReadonly = core::deriveReadonlyToken(active);
  ASSERT_OK(expiredReadonly);
  ASSERT_OK(activeReadonly);
  ASSERT_ERROR(validate(*expiredReadonly), StatusCode::kAuthenticationFail);
  ASSERT_ERROR(validate(*activeReadonly), MgmtdCode::kNotAdmin);
}

TEST_F(ValidateStorageAdminTest, RevocationIgnoresPopulatedUserCache) {
  const auto token = core::encodeUserToken(42, 1);
  ASSERT_OK(folly::coro::blockingWait(addUser(flat::Uid(42), true, token)));
  ASSERT_OK(folly::coro::blockingWait(state_->userStore_.getUser(token)));
  ASSERT_OK(validate(token));

  auto revokeAdmin = [&]() -> CoTryTask<void> {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await users_.setUserAttr(*txn, flat::Uid(42), "", nullptr, std::nullopt, false));
    co_return co_await txn->commit();
  };
  ASSERT_OK(folly::coro::blockingWait(revokeAdmin()));
  auto cached = folly::coro::blockingWait(state_->userStore_.getUser(token));
  ASSERT_OK(cached);
  ASSERT_TRUE(cached->admin);
  ASSERT_ERROR(validate(token), MgmtdCode::kNotAdmin);

  auto rotateToken = [&]() -> CoTryTask<void> {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await users_.setUserAttr(*txn, flat::Uid(42), "", nullptr, std::nullopt, true));
    CO_RETURN_ON_ERROR(co_await users_.setUserToken(*txn, flat::Uid(42), core::encodeUserToken(42, 2), true, 5, 1_s));
    co_return co_await txn->commit();
  };
  ASSERT_OK(folly::coro::blockingWait(rotateToken()));
  ASSERT_OK(folly::coro::blockingWait(state_->userStore_.getUser(token)));
  ASSERT_ERROR(validate(token), StatusCode::kAuthenticationFail);
  ASSERT_OK(validate(core::encodeUserToken(42, 2)));

  auto remove = [&]() -> CoTryTask<void> {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await users_.removeUser(*txn, flat::Uid(42)));
    co_return co_await txn->commit();
  };
  ASSERT_OK(folly::coro::blockingWait(remove()));
  ASSERT_ERROR(validate(token), StatusCode::kAuthenticationFail);
}

TEST_F(ValidateStorageAdminTest, InvalidatingTokensClearsSecondaryTokens) {
  auto setToken = [&](flat::Uid uid, const String &token, bool invalidate) -> CoTryTask<flat::UserAttr> {
    auto txn = engine_->createReadWriteTransaction();
    auto updated = co_await users_.setUserToken(*txn, uid, token, invalidate, 5, 7_d);
    CO_RETURN_ON_ERROR(updated);
    CO_RETURN_ON_ERROR(co_await txn->commit());
    co_return *updated;
  };

  // Scenario 1: Rotate T1 -> T2, then invalidate with T3.
  const flat::Uid uid(42);
  const auto t1 = core::encodeUserToken(42, 1);
  const auto t2 = core::encodeUserToken(42, 2);
  const auto t3 = core::encodeUserToken(42, 3);

  ASSERT_OK(folly::coro::blockingWait(addUser(uid, false, t1)));

  auto afterRotation = folly::coro::blockingWait(setToken(uid, t2, false));
  ASSERT_OK(afterRotation);

  // T1 should now be a valid secondary token.
  ASSERT_EQ(afterRotation->tokens.size(), 1);
  ASSERT_OK(core::validateUserToken(*afterRotation, t1, UtcClock::now()));

  auto afterRevoke = folly::coro::blockingWait(setToken(uid, t3, true));
  ASSERT_OK(afterRevoke);

  // Neither old token should remain valid.
  ASSERT_ERROR(core::validateUserToken(*afterRevoke, t1, UtcClock::now()), StatusCode::kTokenMismatch);
  ASSERT_ERROR(core::validateUserToken(*afterRevoke, t2, UtcClock::now()), StatusCode::kTokenMismatch);

  // New primary token must remain valid.
  ASSERT_OK(core::validateUserToken(*afterRevoke, t3, UtcClock::now()));
  ASSERT_TRUE(afterRevoke->tokens.empty());

  // Scenario 2: Invalidate using the SAME token as the current primary.
  // This catches the early-return bug.
  const flat::Uid uid2(43);
  const auto oldToken = core::encodeUserToken(43, 1);
  const auto currentToken = core::encodeUserToken(43, 2);

  ASSERT_OK(folly::coro::blockingWait(addUser(uid2, false, oldToken)));

  auto rotated = folly::coro::blockingWait(setToken(uid2, currentToken, false));
  ASSERT_OK(rotated);

  auto invalidated = folly::coro::blockingWait(setToken(uid2, currentToken, true));
  ASSERT_OK(invalidated);

  ASSERT_ERROR(core::validateUserToken(*invalidated, oldToken, UtcClock::now()), StatusCode::kTokenMismatch);
  ASSERT_OK(core::validateUserToken(*invalidated, currentToken, UtcClock::now()));
  ASSERT_TRUE(invalidated->tokens.empty());
}

class ValidateStorageAdminRetryTest : public ::testing::Test {
 protected:
  ValidateStorageAdminRetryTest() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(1);
    info.clusterId = "auth-test";
    env_->setAppInfo(info);
    env_->setKvEngine(engine_);
    state_ = std::make_unique<MgmtdState>(env_, config_);
  }

  void SetUp() override {
    auto txn = engine_->createReadWriteTransaction();
    ASSERT_OK(folly::coro::blockingWait(users_.addUser(*txn, flat::Uid(42), "test", {}, false, true, token_)));
    ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  }

  Result<ValidateStorageAdminRsp> validate() {
    ValidateStorageAdminOperation operation(ValidateStorageAdminReq::create("auth-test", user_));
    return folly::coro::blockingWait(operation.handle(*state_));
  }

  auto authorizeConfig(Duration budget) {
    return folly::coro::blockingWait(authorizeConfigUpdate(*state_, 0, user_, budget));
  }

  const String token_ = core::encodeUserToken(42, 1);
  const flat::UserInfo user_{flat::Uid(0), flat::Gid(0), token_};
  std::shared_ptr<core::ServerEnv> env_ = std::make_shared<core::ServerEnv>();
  std::shared_ptr<InjectedFailuresMemKVEngine> engine_ = std::make_shared<InjectedFailuresMemKVEngine>();
  MgmtdConfig config_;
  core::UserStore users_;
  std::unique_ptr<MgmtdState> state_;
};

TEST_F(ValidateStorageAdminRetryTest, RetriesTransientReadFailuresAtAFreshVersion) {
  engine_->failuresLeft_ = 1;
  ASSERT_OK(validate());
  ASSERT_EQ(engine_->failuresLeft_, 0);
}

TEST_F(ValidateStorageAdminRetryTest, DeadlineStopsRetrying) {
  config_.set_storage_admin_validation_timeout(1_ms);
  engine_->failuresLeft_ = std::numeric_limits<size_t>::max();
  ASSERT_ERROR(validate(), RPCCode::kTimeout);
}

TEST_F(ValidateStorageAdminRetryTest, CoreRequestBudgetStopsRetrying) {
  engine_->failuresLeft_ = 1;
  ASSERT_ERROR(authorizeConfig(1_ms), RPCCode::kTimeout);
}

TEST_F(ValidateStorageAdminRetryTest, CoreDeadlineCancelsBlockedTransaction) {
  CancellationSource blockedRead;
  engine_->blockedRead_ = &blockedRead;
  ASSERT_ERROR(authorizeConfig(50_ms), RPCCode::kTimeout);
  ASSERT_TRUE(blockedRead.isCancellationRequested());
  engine_->blockedRead_ = nullptr;
  ASSERT_OK(authorizeConfig(1_s));
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
