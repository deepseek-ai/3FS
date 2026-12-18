#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKVEngine.h"
#include "fdb/FDBTransaction.h"
#include "meta/components/MetaCache.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {
namespace {
using namespace meta_cache_directory;
namespace cache_client = meta_cache_directory::client;
using cache_client::ControlView;
using cache_client::Writer;
using TrackedMemTransaction = cache_client::TrackedTransaction<kv::MemTransaction>;

class MetadataPolicy final : public cache_client::KeyPolicy {
 public:
  void dependencies(std::string_view key, std::vector<Dependency> &out) const override {
    MetaKeyPolicy::dependenciesOf(key, out);
    if (omitPrefix && !out.empty() && out.back().kind == Dependency::Kind::Prefix) out.pop_back();
  }
  void committed(std::span<const String> keys) const override { committedKeys.assign(keys.begin(), keys.end()); }
  bool omitPrefix = false;
  mutable std::vector<String> committedKeys;
};

TEST(TestMetadataWriteGuard, NativeMemTransactionRejectsAllMetadataMutations) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::mem::MemKV memory;
    kv::MemTransaction txn(memory);
    const auto inode = Inode::packKey(InodeId(42));
    const auto dentry = DirEntry::packKey(InodeId(42), "child");
    const String stampedValue(10, '\xff');
    for (const auto &key : {inode, dentry}) {
      CO_ASSERT_OK(co_await txn.set("USERnormal", "must not partially commit"));
      CO_ASSERT_ERROR(co_await txn.set(key, "value"), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.commit(), StatusCode::kInvalidArg);
      txn.reset();
      CO_ASSERT_ERROR(co_await txn.clear(key), StatusCode::kInvalidArg);
      txn.reset();
      CO_ASSERT_ERROR(co_await txn.setVersionstampedValue(key, stampedValue, 0), StatusCode::kInvalidArg);
      txn.reset();
    }
    CO_ASSERT_OK(co_await txn.set("USERnormal", "allowed"));
    CO_ASSERT_OK(co_await txn.commit());
    kv::MemTransaction reader(memory);
    auto value = co_await reader.get("USERnormal");
    CO_ASSERT_OK(value);
    EXPECT_EQ(*value, std::optional<String>("allowed"));
    auto absent = co_await reader.get(inode);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->has_value());
  }());
}

TEST(TestMetadataWriteGuard, NativeFdbRejectsBeforeCreatingTheDatabaseTransaction) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    // No FDB connection is necessary: guard failures precede native creation.
    kv::FDBTransaction txn(std::shared_ptr<kv::fdb::DB>{});
    const auto key = Inode::packKey(InodeId(42));
    CO_ASSERT_ERROR(co_await txn.set(key, "value"), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await txn.clear(key), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await txn.setVersionstampedValue(key, String(10, '\xff'), 0), StatusCode::kInvalidArg);
    for (const auto &[begin, end] : std::vector<std::pair<String, String>>{{"", "\xff"},
                                                                           {"INOD", "INOE"},
                                                                           {"DENS", "DENU"},
                                                                           {"DENTparent/a", "DENTparent/z"}}) {
      CO_ASSERT_ERROR(co_await txn.clearRange(begin, end), StatusCode::kInvalidArg);
    }
    CO_ASSERT_ERROR(co_await txn.commit(), StatusCode::kInvalidArg);
  }());
}

TEST(TestMetadataWriteGuard, TrackingCannotDiscardARejectedNativeMutation) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    auto store = ControlStore::forTesting(engine, 5_s, 10_s);
    meta_cache_directory::test::MemoryDirectory directory;
    ControlView view(store);
    Writer writer(directory, view);
    MetadataPolicy policy;
    kv::FDBTransaction native(std::shared_ptr<kv::fdb::DB>{});
    CO_ASSERT_ERROR(co_await native.set(Inode::packKey(InodeId(42)), "value"), StatusCode::kInvalidArg);
    cache_client::TrackedTransaction<kv::FDBTransaction> tracked(std::move(native), writer, policy);
    CO_ASSERT_ERROR(co_await tracked.commit(), StatusCode::kInvalidArg);
    tracked.reset();
    CO_ASSERT_ERROR(co_await tracked.kv::FDBTransaction::clearRange("DENT", "DENU"), StatusCode::kInvalidArg);
    co_await writer.stop();
  }());
}

TEST(TestMetadataWriteGuard, StoreHelpersRejectUntrackedTransactions) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::mem::MemKV memory;
    kv::MemTransaction txn(memory);
    const Inode inode(InodeId(42));
    const auto dentry = DirEntry::newFile(InodeId(42), "file", InodeId(43));
    CO_ASSERT_ERROR(co_await inode.store(txn), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await inode.remove(txn), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await dentry.store(txn), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await dentry.remove(txn), StatusCode::kInvalidArg);
  }());
}

TEST(TestMetadataWriteGuard, QualifiedNativeWritesAndCommitCannotBypassWriter) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    auto store = ControlStore::forTesting(engine, 5_s, 10_s);
    meta_cache_directory::test::MemoryDirectory directory;
    ControlView view(store);
    Writer writer(directory, view);
    MetadataPolicy policy;
    TrackedMemTransaction txn(engine.getKV(), writer, policy);
    const auto key = Inode::packKey(InodeId(42));
    CO_ASSERT_OK(co_await txn.kv::MemTransaction::set(key, "tracked"));
    CO_ASSERT_ERROR(co_await txn.kv::MemTransaction::commit(), StatusCode::kInvalidArg);
    // Missing permits refuse the normal commit too, preserving the write set.
    EXPECT_TRUE((co_await txn.commit()).hasError());
    CO_ASSERT_OK(co_await view.refresh());
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(policy.committedKeys, std::vector<String>{key});
    CO_ASSERT_ERROR(co_await txn.kv::MemTransaction::commit(), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await txn.kv::MemTransaction::set(key, "reuse"), StatusCode::kInvalidArg);
    txn.reset();
    CO_ASSERT_ERROR(co_await txn.setVersionstampedKey(key + String(10, '\xff'), 12, "unknown key"),
                    StatusCode::kInvalidArg);
    txn.reset();
    CO_ASSERT_OK(co_await txn.clear(key));
    CO_ASSERT_OK(co_await txn.commit());
    co_await writer.stop();
  }());
}

TEST(TestMetadataWriteGuard, DentryRequiresPointAndParentDependencies) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::MemKVEngine engine;
    auto store = ControlStore::forTesting(engine, 5_s, 10_s);
    meta_cache_directory::test::MemoryDirectory directory;
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    MetadataPolicy policy;
    policy.omitPrefix = true;
    TrackedMemTransaction txn(engine.getKV(), writer, policy);
    const auto key = DirEntry::packKey(InodeId(42), "child");
    CO_ASSERT_ERROR(co_await txn.set(key, "value"), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await txn.commit(), StatusCode::kInvalidArg);
    txn.reset();
    policy.omitPrefix = false;
    CO_ASSERT_OK(co_await txn.setVersionstampedValue(key, String(10, '\xff'), 0));
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(policy.committedKeys, std::vector<String>{key});
    co_await writer.stop();
  }());
}

TEST(TestMetadataWriteGuard, VersionstampedKeysCannotInventMetadataDependencies) {
  folly::coro::blockingWait([]() -> CoTask<void> {
    kv::mem::MemKV memory;
    kv::MemTransaction txn(memory);
    for (const auto &prefix : {String("INOD"), String("DENT"), String("I"), String()}) {
      const auto key = prefix + String(10, '\xff');
      CO_ASSERT_ERROR(co_await txn.setVersionstampedKey(key, prefix.size(), "value"), StatusCode::kInvalidArg);
      txn.reset();
    }
    const auto normal = String("USER") + String(10, '\xff');
    CO_ASSERT_OK(co_await txn.setVersionstampedKey(normal, 4, "allowed"));
    CO_ASSERT_OK(co_await txn.commit());
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
