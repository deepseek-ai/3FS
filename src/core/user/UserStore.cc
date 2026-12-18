#include "UserStore.h"

#include <fmt/core.h>
#include <folly/logging/xlog.h>

#include "common/kv/KeyPrefix.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/SerDeser.h"
#include "core/user/UserCache.h"
#include "core/user_token/UserToken.h"
#include "fdb/FDBTransaction.h"

namespace hf3fs::core {
namespace {
String packUid(Uid uid) {
  static constexpr auto prefix = kv::KeyPrefix::User;
  String buf;
  buf.reserve(sizeof(prefix) + sizeof(Uid::UnderlyingType));
  Serializer ser(buf);
  ser.put(prefix);
  ser.put(uid.toUnderType());
  return buf;
}

Result<Void> ensureTokenMatchUid(std::string_view token, flat::Uid uid) {
  auto decoded = decodeUserToken(token);
  RETURN_ON_ERROR(decoded);
  if (decoded->readonly) {
    // stored tokens must be read-write: read-only tokens are derived on the fly, never stored
    return makeError(StatusCode::kInvalidFormat, "Could not set a read-only token");
  }
  if (flat::Uid(decoded->uid) != uid) {
    return makeError(StatusCode::kInvalidFormat, "Could not set token from other uid");
  }
  return Void{};
}
}  // namespace

CoTryTask<std::optional<UserAttr>> UserStore::getUser(IReadOnlyTransaction &txn, Uid uid) {
  auto key = packUid(uid);
  auto getResult = co_await txn.get(key);
  CO_RETURN_ON_ERROR(getResult);
  if (!getResult->has_value()) {
    co_return std::nullopt;
  }
  auto value = **getResult;
  XLOGF(DBG,
        "key value {:02x} {:02x}",
        fmt::join(key.data(), key.data(), ","),
        fmt::join(value.data(), value.data(), ","));
  UserAttr attr;
  CO_RETURN_ON_ERROR(serde::deserialize(attr, **getResult));
  attr.uid = uid;  // old versions of UserAttr didn't persist uid
  co_return attr;
}

CoTryTask<UserAttr> UserStore::addUser(IReadWriteTransaction &txn,
                                       Uid uid,
                                       String name,
                                       std::vector<Gid> groups,
                                       bool isRootUser,
                                       bool isAdmin,
                                       std::string_view token,
                                       flat::UserCapabilities capabilities) {
  auto key = packUid(uid);
  auto getResult = co_await txn.get(key);
  CO_RETURN_ON_ERROR(getResult);
  if (getResult->has_value()) co_return makeError(MetaCode::kExists);

  UserAttr attr;
  attr.name = std::move(name);
  attr.uid = uid;
  attr.gid = flat::Gid(uid);
  attr.groups = std::move(groups);
  attr.root = isRootUser;
  attr.admin = isAdmin;
  attr.capabilities = capabilities;

  if (!token.empty()) {
    CO_RETURN_ON_ERROR(ensureTokenMatchUid(token, uid));
    attr.token = token;
  } else {
    attr.token = encodeUserToken(uid);
  }

  CO_RETURN_ON_ERROR(co_await txn.set(key, serde::serialize(attr)));
  co_return attr;
}

CoTryTask<void> UserStore::removeUser(IReadWriteTransaction &txn, Uid uid) {
  auto fetchResult = co_await getUser(txn, uid);
  CO_RETURN_ON_ERROR(fetchResult);
  if (!fetchResult->has_value()) {
    co_return makeError(MetaCode::kNotFound, fmt::format("Uid {} not found", uid.toUnderType()));
  }
  auto key = packUid(uid);
  co_return co_await txn.clear(key);
}

CoTryTask<UserAttr> UserStore::setUserAttr(IReadWriteTransaction &txn,
                                           Uid uid,
                                           std::string_view newName,
                                           const std::vector<Gid> *gids,
                                           std::optional<bool> isRootUser,
                                           std::optional<bool> isAdmin,
                                           std::optional<flat::UserCapabilities> capabilities,
                                           CapsOperation capsOperation) {
  auto fetchResult = co_await getUser(txn, uid);
  CO_RETURN_ON_ERROR(fetchResult);
  if (!fetchResult->has_value()) {
    co_return makeError(MetaCode::kNotFound, fmt::format("Uid {} not found", uid.toUnderType()));
  }

  const auto &user = **fetchResult;
  auto newUser = user;

  if (!newName.empty()) {
    newUser.name = newName;
  }

  if (gids) {
    newUser.groups = *gids;
  }
  if (isRootUser) {
    newUser.root = *isRootUser;
  }
  if (isAdmin) {
    newUser.admin = *isAdmin;
  }
  if (capabilities) {
    auto current = user.capabilities.toUnderType();
    auto mask = capabilities->toUnderType();
    switch (capsOperation) {
      case CapsOperation::Replace:
        newUser.capabilities = *capabilities;
        break;
      case CapsOperation::Add:
        newUser.capabilities = current | mask;
        break;
      case CapsOperation::Remove:
        newUser.capabilities = current & ~mask;
        break;
    }
  }
  if (newUser != user) {
    CO_RETURN_ON_ERROR(co_await txn.set(packUid(uid), serde::serialize(newUser)));
  }
  co_return newUser;
}

CoTryTask<UserAttr> UserStore::setUserToken(IReadWriteTransaction &txn,
                                            Uid uid,
                                            std::string_view newToken,
                                            bool invalidateExistedToken,
                                            size_t maxTokens,
                                            Duration tokenLifetimeExtendLength) {
  auto fetchResult = co_await getUser(txn, uid);
  CO_RETURN_ON_ERROR(fetchResult);
  if (!fetchResult->has_value()) {
    co_return makeError(MetaCode::kNotFound, fmt::format("Uid {} not found", uid.toUnderType()));
  }

  const auto &user = **fetchResult;
  auto newUser = user;

  String newTokenStr(newToken);
  if (!newTokenStr.empty()) {
    CO_RETURN_ON_ERROR(ensureTokenMatchUid(newTokenStr, uid));
  } else {
    newTokenStr = encodeUserToken(uid);
  }
  CO_RETURN_ON_ERROR(
      newUser.addNewToken(newTokenStr, UtcClock::now(), invalidateExistedToken, maxTokens, tokenLifetimeExtendLength));
  if (newUser != user) {
    CO_RETURN_ON_ERROR(co_await txn.set(packUid(uid), serde::serialize(newUser)));
  }
  co_return newUser;
}

CoTryTask<std::vector<UserAttr>> UserStore::listUsers(IReadOnlyTransaction &txn) {
  auto listRes = co_await kv::TransactionHelper::listByPrefix(txn, kv::toStr(kv::KeyPrefix::User), {});
  CO_RETURN_ON_ERROR(listRes);

  std::vector<UserAttr> res;
  for (const auto &kv : *listRes) {
    kv::KeyPrefix keyPrefix;
    Uid::UnderlyingType uid;
    CO_RETURN_ON_ERROR(Deserializer::deserRawArgs(kv.key, keyPrefix, uid));

    UserAttr attr;
    CO_RETURN_ON_ERROR(serde::deserialize(attr, kv.value));
    attr.uid = Uid(uid);
    res.push_back(std::move(attr));
  }
  co_return res;
}

}  // namespace hf3fs::core
