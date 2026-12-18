#include <boost/thread/barrier.hpp>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <gtest/gtest.h>
#include <set>
#include <thread>

#include "fdb/FDBRetryStrategy.h"
#include "meta_cache_directory/client/TrackedTransaction.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta_cache_directory::test {
using client::ControlView;
using client::KeyPolicy;
using TrackedTransaction = client::TrackedTransaction<kv::FDBTransaction>;
using client::Writer;
namespace {

// Keys under `tracked/` (pinned to shard 0) and DENT keys (see metaKey()) are
// cached; everything else is not. Committed values are only ever recorded for
// INOD/DENT keys.
class TestPolicy final : public KeyPolicy {
 public:
  void dependencies(std::string_view key, std::vector<Dependency> &out) const override {
    if (kv::IReadWriteTransaction::isMetadataKey(key)) {
      metaDependencies(key, out);
    } else if (key.starts_with("tracked/")) {
      out.push_back(inShard(Dependency::point(key)));
    }
  }
  void committed(std::span<const String> keys) const override {
    for (const auto &key : keys) committedKeys.push_back(key);
  }
  bool cacheReads(std::string_view key) const noexcept override {
    return enableReads && (key.starts_with("tracked/") || kv::IReadWriteTransaction::isMetadataKey(key));
  }
  void loaded(std::string_view key, const std::optional<String> &value, int64_t version) const noexcept override {
    loadedValues.push_back({String(key), value, version});
  }
  bool readsNeedVersion() const noexcept override { return needVersion; }
  bool cacheCommits(std::string_view key) const noexcept override { return cacheReads(key); }
  void committedValues(CommittedValues values, int64_t version) const noexcept override {
    filledValues.emplace_back(std::move(values), version);
    if (onFill) onFill();
  }

  struct Loaded {
    String key;
    std::optional<String> value;
    int64_t version;
  };
  bool enableReads = false;
  bool needVersion = false;
  std::function<void()> onFill;
  mutable std::vector<Loaded> loadedValues;
  mutable std::vector<std::pair<CommittedValues, int64_t>> filledValues;
  mutable std::vector<String> committedKeys;
};

kv::FDBTransaction plain(kv::fdb::DB &db) { return kv::FDBTransaction(kv::fdb::Transaction(db)); }

class TestTrackedTransaction : public CacheFDBTestBase {
 protected:
  String prefix() { return "unittest.tracked." + Uuid::random().toHexString() + "/"; }
  CoTryTask<std::optional<String>> read(std::string_view key) {
    kv::FDBTransaction txn{kv::fdb::Transaction(db_)};
    co_return co_await txn.get(key);
  }
};

TEST_F(TestTrackedTransaction, OnlyTrackedKeysRegister) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;

    {
      TrackedTransaction txn(plain(db_), writer, policy);
      CO_ASSERT_OK(co_await txn.set(name + "plain", "value"));
      CO_ASSERT_OK(co_await txn.commit());
      EXPECT_EQ(directory.beginCalls, 0);
      EXPECT_TRUE(policy.committedKeys.empty());
    }
    const auto key = "tracked/" + name;
    const auto bucket = inShard(Dependency::point(key)).bucket();
    TrackedTransaction txn(plain(db_), writer, policy);
    CO_ASSERT_OK(co_await txn.set(key, "value"));
    CO_ASSERT_OK(co_await txn.clear(name + "plain"));
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(directory.beginCalls, 1);
    // Only the tracked key is reported, and only once committed.
    EXPECT_EQ(policy.committedKeys, std::vector<String>{key});

    EXPECT_EQ(directory.word(bucket), uint64_t(txn.getCommittedVersion()));
    auto value = co_await read(key);
    CO_ASSERT_OK(value);
    EXPECT_EQ(value->value_or(""), "value");
    co_await writer.stop();
  }());
}

// The first read starts the read-version request only while something will ask
// for it: a ready read cache, or a Writer that declares fences at commit.
TEST_F(TestTrackedTransaction, PrefetchOnlyWhileCacheReadsOrFencesNeedTheVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    ControlView view(store);
    Writer::Config skipping;
    skipping.set_unsafe_skip_bypass_write_fences(true);
    Writer fenced(directory, view);
    Writer unfenced(directory, view, skipping);
    TestPolicy policy;
    for (bool needVersion : {false, true}) {
      policy.needVersion = needVersion;
      EXPECT_TRUE(TrackedTransaction(plain(db_), fenced, policy).prefetchesReadVersionOnRead());
      EXPECT_EQ(TrackedTransaction(plain(db_), unfenced, policy).prefetchesReadVersionOnRead(), needVersion);
    }
    // Plain engine transactions never prefetch.
    EXPECT_FALSE(plain(db_).prefetchesReadVersionOnRead());
    co_await fenced.stop();
    co_await unfenced.stop();
  }());
}

TEST_F(TestTrackedTransaction, ReadAdmissionSkipsMutationsAndSuppressedAttempts) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    ControlView view(store);
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto key = "tracked/" + prefix();
    {
      auto seed = plain(db_);
      CO_ASSERT_OK(co_await seed.set(key, "durable"));
      CO_ASSERT_OK(co_await seed.commit());
    }

    TrackedTransaction txn(plain(db_), writer, policy);
    CO_ASSERT_OK(co_await txn.get(key));
    CO_ASSERT_OK(co_await txn.snapshotGet(key));
    EXPECT_EQ(policy.loadedValues.size(), 2);
    if (policy.loadedValues.size() != 2) co_return;
    auto version = co_await txn.getReadVersion();
    CO_ASSERT_OK(version);
    for (const auto &loaded : policy.loadedValues) {
      EXPECT_EQ(loaded.key, key);
      EXPECT_EQ(loaded.value, std::optional<String>("durable"));
      EXPECT_EQ(loaded.version, *version);
    }
    CO_ASSERT_OK(co_await txn.get(prefix()));
    EXPECT_EQ(policy.loadedValues.size(), 2);  // uncacheable keys never fill

    // The native mutation hook also sees explicitly qualified Base calls.
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::set(key, "uncommitted"));
    EXPECT_FALSE(txn.cacheFillAllowed());
    auto local = co_await txn.snapshotGet(key);
    CO_ASSERT_OK(local);
    EXPECT_EQ(*local, std::optional<String>("uncommitted"));
    EXPECT_EQ(policy.loadedValues.size(), 2);

    txn.reset();
    EXPECT_TRUE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::clear(key));
    auto removed = co_await txn.get(key);
    CO_ASSERT_OK(removed);
    EXPECT_FALSE(removed->has_value());
    EXPECT_EQ(policy.loadedValues.size(), 2);

    txn.reset();
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::clearRange(key, kv::TransactionHelper::keyAfter(key)));
    EXPECT_FALSE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.get(key));
    EXPECT_EQ(policy.loadedValues.size(), 2);

    txn.reset();
    txn.disableCacheFill();
    CO_ASSERT_OK(co_await txn.get(key));
    EXPECT_FALSE(txn.cacheFillAllowed());
    EXPECT_EQ(policy.loadedValues.size(), 2);

    txn.reset();
    CO_ASSERT_OK(co_await txn.snapshotGet(key));
    EXPECT_EQ(policy.loadedValues.size(), 3);
    CO_ASSERT_OK(co_await txn.cancel());
    EXPECT_FALSE(txn.cacheFillAllowed());
    txn.reset();
    EXPECT_TRUE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.get(key));
    EXPECT_EQ(policy.loadedValues.size(), 4);
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_FALSE(txn.cacheFillAllowed());
    EXPECT_TRUE(policy.filledValues.empty());  // no committed write version
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, DirectFillRunsAfterDirectoryFinish) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto key = metaKey("direct");
    const auto bucket = Dependency::point(key).bucket();
    TrackedTransaction txn(plain(db_), writer, policy);
    policy.onFill = [&] {
      EXPECT_EQ(directory.finishCalls, 1);
      EXPECT_EQ(directory.word(bucket), uint64_t(txn.getCommittedVersion()));
      EXPECT_FALSE(txn.cacheFillAllowed());
      EXPECT_EQ(policy.committedKeys, std::vector<String>{key});
    };
    CO_ASSERT_OK(co_await txn.set(key, "committed"));
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(policy.filledValues.size(), 1);
    if (policy.filledValues.size() != 1) co_return;
    CO_ASSERT_EQ(policy.filledValues.front().first.size(), 1);
    EXPECT_EQ(policy.filledValues.front().first.begin()->first, key);
    EXPECT_EQ(policy.filledValues.front().first.begin()->second, std::optional<String>("committed"));
    EXPECT_EQ(policy.filledValues.front().second, txn.getCommittedVersion());
    auto value = co_await read(key);
    CO_ASSERT_OK(value);
    EXPECT_EQ(*value, std::optional<String>("committed"));
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, OnlyKeysWrittenOnceProduceCommittedValues) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto single = metaKey("single");
    const auto removed = metaKey("removed");
    const auto rewritten = metaKey("rewritten");
    const auto recleared = metaKey("recleared");
    const auto bypassed = metaKey("bypassed");
    using Values = KeyPolicy::CommittedValues;
    TrackedTransaction txn(plain(db_), writer, policy);
    CO_ASSERT_OK(co_await txn.set(single, "value"));
    CO_ASSERT_OK(co_await txn.clear(removed));
    // A key written more than once is never reported, whichever path the
    // writes take, and a write bypassing the override records no value.
    CO_ASSERT_OK(co_await txn.set(rewritten, "first"));
    CO_ASSERT_OK(co_await txn.clear(rewritten));
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::set(rewritten, "final"));
    CO_ASSERT_OK(co_await txn.set(recleared, "discarded"));
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::clear(recleared));
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::set(bypassed, "unrecorded"));
    CO_ASSERT_OK(co_await txn.commit());
    CO_ASSERT_EQ(policy.filledValues.size(), 1);
    EXPECT_EQ(policy.filledValues.front().first, (Values{{single, "value"}, {removed, std::nullopt}}));
    EXPECT_EQ(policy.filledValues.front().second, txn.getCommittedVersion());
    EXPECT_TRUE(policy.loadedValues.empty());  // no post-commit data read
    const std::vector<std::pair<String, std::optional<String>>> stored{{single, "value"},
                                                                       {removed, std::nullopt},
                                                                       {rewritten, "final"},
                                                                       {recleared, std::nullopt},
                                                                       {bypassed, "unrecorded"}};
    for (const auto &[key, expected] : stored) {
      auto value = co_await read(key);
      CO_ASSERT_OK(value);
      EXPECT_EQ(*value, expected);
    }

    // A value refused when written is not admitted later, even if the
    // cacheability decision changes before the commit.
    txn.reset();
    policy.enableReads = false;
    CO_ASSERT_OK(co_await txn.set(single, "unadmitted"));
    policy.enableReads = true;
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(policy.filledValues.size(), 1);

    // Each attempt counts its own writes.
    txn.reset();
    CO_ASSERT_OK(co_await txn.set(single, "abandoned"));
    txn.reset();
    CO_ASSERT_OK(co_await txn.set(single, "after-reset"));
    CO_ASSERT_OK(co_await txn.commit());
    CO_ASSERT_EQ(policy.filledValues.size(), 2);
    EXPECT_EQ(policy.filledValues.back().first, (Values{{single, "after-reset"}}));

    // Concurrent same-key writes may complete in another order than the engine
    // applied them: none is reported, while the engine commits its winner.
    txn.reset();
    constexpr size_t threads = 8;
    {
      boost::barrier ready(threads);
      std::vector<std::thread> workers;
      for (size_t index = 0; index < threads; ++index) {
        workers.emplace_back([&, index] {
          ready.wait();
          EXPECT_FALSE(folly::coro::blockingWait(txn.set(rewritten, std::to_string(index))).hasError());
        });
      }
      for (auto &worker : workers) worker.join();
    }
    auto winner = co_await txn.snapshotGet(rewritten);
    CO_ASSERT_OK(winner);
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(policy.filledValues.size(), 2);
    auto committed = co_await read(rewritten);
    CO_ASSERT_OK(committed);
    EXPECT_EQ(*committed, *winner);

    // Concurrent writes of distinct keys are all reported.
    txn.reset();
    std::vector<String> keys;
    for (size_t index = 0; index < threads; ++index) keys.push_back(metaKey("concurrent" + std::to_string(index)));
    {
      boost::barrier ready(threads);
      std::vector<std::thread> workers;
      for (size_t index = 0; index < threads; ++index) {
        workers.emplace_back([&, index] {
          ready.wait();
          EXPECT_FALSE(folly::coro::blockingWait(txn.set(keys[index], std::to_string(index))).hasError());
        });
      }
      for (auto &worker : workers) worker.join();
    }
    CO_ASSERT_OK(co_await txn.commit());
    CO_ASSERT_EQ(policy.filledValues.size(), 3);
    Values expected;
    for (size_t index = 0; index < threads; ++index) expected.emplace(keys[index], std::to_string(index));
    EXPECT_EQ(policy.filledValues.back().first, expected);
    EXPECT_TRUE(policy.loadedValues.empty());  // the observed winner was RYW
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, QualifiedNativeLifecycleDropsAbandonedPayloads) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto name = "tracked/" + prefix();
    const auto abandoned = metaKey("abandoned");
    const auto current = metaKey("current");
    TrackedTransaction txn(plain(db_), writer, policy);
    CO_ASSERT_OK(co_await txn.set(abandoned, "old-attempt"));
    txn.kv::FDBTransaction::reset();
    EXPECT_TRUE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.set(current, "after-native-reset"));
    CO_ASSERT_OK(co_await txn.commit());
    CO_ASSERT_EQ(policy.filledValues.size(), 1);
    CO_ASSERT_EQ(policy.filledValues.back().first.size(), 1);
    EXPECT_EQ(policy.filledValues.back().first.begin()->first, current);
    EXPECT_EQ(policy.filledValues.back().first.begin()->second, std::optional<String>("after-native-reset"));
    EXPECT_EQ(policy.committedKeys, std::vector<String>{current});

    txn.kv::FDBTransaction::reset();
    txn.setReadVersion(1);
    CO_ASSERT_OK(co_await txn.set(abandoned, "before-native-retry"));
    auto expired = co_await txn.get(name + "unwritten");
    CO_ASSERT_ERROR(expired, TransactionCode::kTooOld);
    CO_ASSERT_TRUE(co_await txn.kv::FDBTransaction::onError(txn.errcode()));
    EXPECT_TRUE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.set(current, "after-native-retry"));
    CO_ASSERT_OK(co_await txn.commit());
    CO_ASSERT_EQ(policy.filledValues.size(), 2);
    CO_ASSERT_EQ(policy.filledValues.back().first.size(), 1);
    EXPECT_EQ(policy.filledValues.back().first.begin()->first, current);
    EXPECT_EQ(policy.filledValues.back().first.begin()->second, std::optional<String>("after-native-retry"));
    EXPECT_EQ(policy.committedKeys, (std::vector<String>{current, current}));

    txn.kv::FDBTransaction::reset();
    CO_ASSERT_OK(co_await txn.set(abandoned, "before-native-cancel"));
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::cancel());
    // Bypassing the override leaves the cache usable, but a canceled
    // transaction reads, and therefore admits, nothing.
    CO_ASSERT_TRUE((co_await txn.get(current)).hasError());
    EXPECT_TRUE(policy.loadedValues.empty());
    txn.kv::FDBTransaction::reset();
    EXPECT_TRUE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.set(current, "after-native-cancel"));
    CO_ASSERT_OK(co_await txn.commit());
    CO_ASSERT_EQ(policy.filledValues.size(), 3);
    CO_ASSERT_EQ(policy.filledValues.back().first.size(), 1);
    EXPECT_EQ(policy.filledValues.back().first.begin()->first, current);
    EXPECT_EQ(policy.filledValues.back().first.begin()->second, std::optional<String>("after-native-cancel"));
    auto missing = co_await read(abandoned);
    CO_ASSERT_OK(missing);
    EXPECT_FALSE(missing->has_value());
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, CacheUseNarrowsWithinAnAttemptAndReadsShareOneVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    ControlView view(store);
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto key = "tracked/" + prefix();
    TrackedTransaction txn(plain(db_), writer, policy);

    // A caller doing its own admission reads the same value without the hook.
    EXPECT_TRUE(txn.cacheUsable());
    CO_ASSERT_OK(co_await txn.snapshotGetNoFill(key));
    EXPECT_TRUE(policy.loadedValues.empty());

    // However many reads are admitted, the engine is asked for the version once.
    meta::server::CollectedSamples drained;
    for (size_t i = 0; i < 3; ++i) CO_ASSERT_OK(co_await txn.get(key));
    const auto version = co_await txn.getReadVersion();
    CO_ASSERT_OK(version);
    EXPECT_EQ(meta::server::CollectedSamples().sum("fdb_total_count_get_read_version"), 1);
    CO_ASSERT_EQ(policy.loadedValues.size(), 3);
    for (const auto &loaded : policy.loadedValues) EXPECT_EQ(loaded.version, *version);

    // Stopping automatic admission leaves cached reads usable; a mutation does not.
    txn.disableCacheFill();
    EXPECT_TRUE(txn.cacheUsable());
    EXPECT_FALSE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.set(prefix(), "untracked"));
    EXPECT_FALSE(txn.cacheUsable());
    txn.disableCacheFill();
    EXPECT_FALSE(txn.cacheUsable());

    // A new attempt has a new version and full use of the cache again.
    txn.reset();
    EXPECT_TRUE(txn.cacheFillAllowed());
    meta::server::CollectedSamples again;
    CO_ASSERT_OK(co_await txn.get(key));
    EXPECT_EQ(meta::server::CollectedSamples().sum("fdb_total_count_get_read_version"), 1);
    EXPECT_EQ(policy.loadedValues.size(), 4);
    // A transaction that only wrote untracked keys commits without the
    // directory, and admits nothing afterwards either.
    CO_ASSERT_OK(co_await txn.set(prefix(), "untracked"));
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_FALSE(txn.cacheUsable());
    EXPECT_EQ(directory.beginCalls, 0);
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, UnknownMutationPayloadsNeverProduceCommittedValues) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto name = "tracked/" + prefix();
    const auto known = metaKey("known");
    const String stamp(10, '\xff');
    TrackedTransaction txn(plain(db_), writer, policy);
    // A versionstamped value of the key, before or after a recorded write.
    CO_ASSERT_OK(co_await txn.set(known, "candidate"));
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::setVersionstampedValue(known, stamp, 0));
    CO_ASSERT_OK(co_await txn.commit());

    txn.reset();
    CO_ASSERT_OK(co_await txn.setVersionstampedValue(known, stamp, 0));
    CO_ASSERT_OK(co_await txn.set(known, "candidate"));
    CO_ASSERT_OK(co_await txn.commit());

    txn.reset();
    CO_ASSERT_OK(co_await txn.setVersionstampedValue(known, stamp, 0));
    CO_ASSERT_OK(co_await txn.commit());

    // Any range clear drops every value of the attempt.
    txn.reset();
    CO_ASSERT_OK(co_await txn.set(known, "candidate"));
    CO_ASSERT_OK(co_await txn.kv::FDBTransaction::clearRange(name, kv::TransactionHelper::prefixListEndKey(name)));
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_TRUE(policy.filledValues.empty());
    EXPECT_TRUE(policy.loadedValues.empty());

    // Versionstamped keys can never resolve to INOD/DENT, and an INOD/DENT
    // range clear is refused; either leaves the attempt uncommittable.
    txn.reset();
    const auto dentry = String(kv::toStr(kv::KeyPrefix::Dentry));
    CO_ASSERT_ERROR(co_await txn.kv::FDBTransaction::setVersionstampedKey(dentry + stamp, 4, "value"),
                    StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await txn.commit(), StatusCode::kInvalidArg);
    txn.reset();
    CO_ASSERT_OK(co_await txn.set(known, "candidate"));
    CO_ASSERT_ERROR(
        co_await txn.kv::FDBTransaction::clearRange(dentry, kv::TransactionHelper::prefixListEndKey(dentry)),
        StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await txn.commit(), StatusCode::kInvalidArg);
    EXPECT_TRUE(policy.filledValues.empty());
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, RefusedRegistrationLeavesTheWriteSetForAnotherCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    const auto key = "tracked/" + name;

    directory.unavailable = true;
    TrackedTransaction txn(plain(db_), writer, policy);
    CO_ASSERT_OK(co_await txn.set(key, "value"));
    CO_ASSERT_ERROR(co_await txn.commit(), RPCCode::kTimeout);
    EXPECT_TRUE(policy.committedKeys.empty());
    auto value = co_await read(key);
    CO_ASSERT_OK(value);
    EXPECT_FALSE(value->has_value());

    // The same transaction commits once the directory answers: the write set is
    // still registered, not silently committed without the directory.
    directory.unavailable = false;
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(directory.beginCalls, 1);

    EXPECT_EQ(directory.word(inShard(Dependency::point(key)).bucket()), uint64_t(txn.getCommittedVersion()));
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, ConflictClosesTheRegistrationAndTheRetryRegistersAgain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    policy.enableReads = true;
    const auto key = metaKey(name);
    const auto bucket = Dependency::point(key).bucket();
    directory.setWord(bucket, 17);

    TrackedTransaction txn(plain(db_), writer, policy);
    CO_ASSERT_OK(co_await txn.get(key));
    uint64_t published = 0;
    {
      // INOD/DENT writes require tracking; another policy keeps its reports apart.
      TestPolicy other;
      TrackedTransaction newer(plain(db_), writer, other);
      CO_ASSERT_OK(co_await newer.set(key, "newer"));
      CO_ASSERT_OK(co_await newer.commit());
      published = uint64_t(newer.getCommittedVersion());
      EXPECT_EQ(directory.word(bucket), published);
    }
    CO_ASSERT_OK(co_await txn.set(key, "old"));
    CO_ASSERT_ERROR(co_await txn.commit(), TransactionCode::kConflict);
    EXPECT_TRUE(policy.committedKeys.empty());  // a failed commit reports nothing
    EXPECT_TRUE(policy.filledValues.empty());

    EXPECT_EQ(directory.beginCalls, 2);
    EXPECT_EQ(directory.word(bucket), published);  // finished without a bound

    // Exercise the native retry path used by FDBRetryStrategy.
    EXPECT_TRUE(co_await txn.onError(txn.errcode()));
    EXPECT_TRUE(txn.cacheFillAllowed());
    CO_ASSERT_OK(co_await txn.set(key, "retry"));
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(directory.beginCalls, 3);
    EXPECT_EQ(policy.committedKeys, std::vector<String>{key});
    CO_ASSERT_EQ(policy.filledValues.size(), 1);
    CO_ASSERT_EQ(policy.filledValues.front().first.size(), 1);
    EXPECT_EQ(policy.filledValues.front().first.begin()->second, std::optional<String>("retry"));

    EXPECT_EQ(directory.word(bucket), uint64_t(txn.getCommittedVersion()));
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, NativeRetryDropsTheAbandonedWriteSet) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    TrackedTransaction txn(plain(db_), writer, policy);
    kv::FDBRetryStrategy strategy;
    CO_ASSERT_OK(strategy.init(&txn));
    const auto key = "tracked/" + prefix();
    txn.setReadVersion(1);
    CO_ASSERT_OK(co_await txn.set(key, "abandoned"));
    auto expired = co_await txn.get(key + "/other");
    CO_ASSERT_ERROR(expired, TransactionCode::kTooOld);
    CO_ASSERT_OK(co_await strategy.onError(&txn, expired.error()));
    EXPECT_TRUE(txn.cacheFillAllowed());
    // A successful retry need not write anything. There is no registration or
    // committed version for this read-only native transaction.
    CO_ASSERT_OK(co_await txn.commit());
    EXPECT_EQ(directory.beginCalls, 0);
    EXPECT_TRUE(policy.committedKeys.empty());

    auto value = co_await read(key);
    CO_ASSERT_OK(value);
    EXPECT_FALSE(value->has_value());
    co_await writer.stop();
  }());
}

TEST_F(TestTrackedTransaction, ConcurrentMutationsKeepEveryKey) {
  auto store = ControlStore::forTesting(db_, 5_s, 10_s);
  MemoryDirectory directory;
  ControlView view(store);
  ASSERT_OK(folly::coro::blockingWait(view.refresh()));
  Writer writer(directory, view);
  TestPolicy policy;
  TrackedTransaction txn(plain(db_), writer, policy);
  const auto name = "tracked/" + prefix();
  constexpr size_t threads = 8, perThread = 64;
  boost::barrier ready(threads);
  std::vector<std::thread> workers;
  for (size_t thread = 0; thread < threads; ++thread) {
    workers.emplace_back([&, thread] {
      ready.wait();
      for (size_t i = 0; i < perThread; ++i) {
        const auto key = name + std::to_string(thread * perThread + i);
        EXPECT_FALSE(folly::coro::blockingWait(txn.set(key, "value")).hasError());
      }
    });
  }
  for (auto &worker : workers) worker.join();
  ASSERT_OK(folly::coro::blockingWait(view.refresh()));
  ASSERT_OK(folly::coro::blockingWait(txn.commit()));
  EXPECT_EQ(policy.committedKeys.size(), threads * perThread);
  const std::set<String> unique(policy.committedKeys.begin(), policy.committedKeys.end());
  EXPECT_EQ(unique.size(), threads * perThread);
  folly::coro::blockingWait(writer.stop());
}

TEST_F(TestTrackedTransaction, CancellationBeforeOrAfterBeginDoesNotCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TestPolicy policy;
    for (bool beforeBegin : {true, false}) {
      folly::CancellationSource cancellation;
      if (beforeBegin)
        cancellation.requestCancellation();
      else
        directory.afterBegin = [&] { cancellation.requestCancellation(); };
      TrackedTransaction txn(plain(db_), writer, policy);
      const auto key = "tracked/" + prefix();
      CO_ASSERT_OK(co_await txn.set(key, "canceled"));
      auto committed = co_await folly::coro::co_withCancellation(cancellation.getToken(), txn.commit());
      CO_ASSERT_ERROR(committed, TransactionCode::kCanceled);
      directory.afterBegin = {};

      auto value = co_await read(key);
      CO_ASSERT_OK(value);
      EXPECT_FALSE(value->has_value());
    }
    EXPECT_EQ(directory.beginCalls, 1);
    EXPECT_EQ(directory.finishCalls, 1);
    EXPECT_TRUE(policy.committedKeys.empty());
    co_await writer.stop();
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
