#pragma once

#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>

#include "common/utils/Uuid.h"
#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/common/ControlStore.h"
#include "tests/common/kv/fdb/FDBTestBase.h"

namespace hf3fs::meta_cache_directory {

// Tests use the fixed production key prefixes, so every test starts by clearing
// the two key ranges. This keeps repeated runs against the same test FDB
// cluster clean; CI gives each test binary its own loopback cluster.
class CacheFDBTestBase : public kv::FDBTestBase {
 protected:
  void SetUp() override {
    kv::FDBTestBase::SetUp();
    if (HasFatalFailure() || IsSkipped()) return;
    kv::FDBTransaction txn{kv::fdb::Transaction(db_)};
    auto cleared = folly::coro::blockingWait([&]() -> CoTryTask<void> {
      // The ranges must outlive clearRange's coroutine.
      const String controlBegin(kControlPrefix);
      const String tokenBegin(kFencePrefix);
      const auto controlEnd = kv::TransactionHelper::prefixListEndKey(controlBegin);
      const auto tokenEnd = kv::TransactionHelper::prefixListEndKey(tokenBegin);
      CO_RETURN_ON_ERROR(co_await txn.clearRange(controlBegin, controlEnd));
      CO_RETURN_ON_ERROR(co_await txn.clearRange(tokenBegin, tokenEnd));
      co_return co_await txn.commit();
    }());
    if (!cleared) FAIL() << "Cannot clear the meta cache keyspace: " << cleared.error().describe();
  }
};

// Setup helpers for isolated test shards. Install tests keep a Startup context
// explicitly to exercise fixed-baseline retries and supersession.
inline CoTryTask<Control> publishWriteOnly(ControlStore &store, const ShardDescriptor &descriptor) {
  ControlStore::Startup startup{descriptor};
  auto install = co_await store.tryInstall(startup);
  CO_RETURN_ON_ERROR(install);
  if (*install) co_return makeError(StatusCode::kInvalidArg, "test shard already owned");
  auto installed = co_await store.read(descriptor.shard);
  CO_RETURN_ON_ERROR(installed);
  if (!*installed) co_return makeError(StatusCode::kInvalidArg, "installed control record is missing");
  co_return **installed;
}
inline CoTryTask<Control> activate(ControlStore &store, const ShardDescriptor &descriptor) {
  CO_RETURN_ON_ERROR(co_await publishWriteOnly(store, descriptor));
  co_return co_await store.activate(descriptor);
}

// The fixed layout has 128 shards while single-shard fixtures register only
// shard 0. Extend the key until the dependency maps into the requested shard.
inline Dependency inShard(Dependency dependency, uint32_t shard = 0) {
  while (Layout::shardFor(dependency.bucket()) != shard) dependency.key += 'x';
  return dependency;
}

// A unique DENT key whose point and parent-prefix dependencies (see
// MetaKeyPolicy) both map into shard 0. Committed values are only recorded for
// INOD/DENT keys, whose dependencies must name the key itself.
inline String metaKey(std::string_view name) {
  for (;;) {
    String key(kv::toStr(kv::KeyPrefix::Dentry));
    const auto parent = folly::Random::rand64();
    key.append(reinterpret_cast<const char *>(&parent), sizeof(parent));
    if (Layout::shardFor(Dependency::prefix(key).bucket()) != 0) continue;
    key += "unittest.tracked." + Uuid::random().toHexString() + "/";
    key += name;
    while (Layout::shardFor(Dependency::point(key).bucket()) != 0) key += 'x';
    return key;
  }
}
// The dependencies MetaKeyPolicy declares for a metaKey().
inline void metaDependencies(std::string_view key, std::vector<Dependency> &out) {
  out.push_back(Dependency::point(key));
  out.push_back(Dependency::prefix(key.substr(0, 12)));
}
}  // namespace hf3fs::meta_cache_directory
