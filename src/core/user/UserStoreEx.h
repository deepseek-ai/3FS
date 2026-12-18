#pragma once

#include "UserCache.h"
#include "UserStore.h"
#include "common/kv/IKVEngine.h"
#include "common/kv/TransactionRetry.h"

namespace hf3fs::core {

class UserStoreEx {
 public:
  UserStoreEx(kv::IKVEngine &kvEngine, const kv::TransactionRetry &transactionRetry, const UserCache::Config &cacheCfg);

  // When enabled, a validated root token may supply an unregistered UID/GID and supplementary groups.
  CoTryTask<void> authenticate(flat::UserInfo &userInfo, bool allowAnyUidGid = false);
  // If `readonly` is non-null, it is set to whether `token` is a read-only derived token.
  CoTryTask<flat::UserAttr> getUser(std::string_view token, bool *readonly = nullptr);
  CoTryTask<flat::UserAttr> getUser(flat::Uid uid);

  // Always reads the supplied transaction; never consults or updates UserCache.
  // Authorization callers must supply a transaction with a fresh read version.
  CoTryTask<flat::UserAttr> getUserUncached(kv::IReadOnlyTransaction &txn,
                                            std::string_view token,
                                            bool *readonly = nullptr);

  UserCache &cache() { return userCache_; }

 private:
  kv::IKVEngine &kvEngine_;
  const kv::TransactionRetry &transactionRetry_;
  UserStore userStore_;
  UserCache userCache_;
};
}  // namespace hf3fs::core
