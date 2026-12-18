#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <gtest/gtest.h>

#include "common/serde/Serde.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta/store/ops/CachedOpTestBase.h"

namespace hf3fs::meta::server {
namespace {

// Business transactions use the actual backend. Any post-commit readback
// would need a new transaction and is counted here (including an attempted
// readonly transaction returning nullptr).
class CommitProbeEngine final : public kv::IKVEngine {
 public:
  explicit CommitProbeEngine(std::shared_ptr<kv::IKVEngine> base)
      : base_(std::move(base)) {}
  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    ++readonlyTransactions;
    return nullptr;
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    ++writeTransactions;
    return base_->createReadWriteTransaction();
  }
  size_t readonlyTransactions = 0;
  size_t writeTransactions = 0;

 private:
  std::shared_ptr<kv::IKVEngine> base_;
};

template <typename KV>
class TestCommitValueCache : public CachedOpTestBase<KV> {};
TYPED_TEST_SUITE(TestCommitValueCache, CachedOpTestTypes);

TYPED_TEST(TestCommitValueCache, FinalMutationFillsWithoutCreatingAReadbackTransaction) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto source = std::make_shared<CommitProbeEngine>(this->kvEngine());
    CacheAwareKVEngine engine(source, *this->stack_.writer, *this->stack_.metaCache);
    auto written = this->file(InodeId(200001));
    written.acl.perm = p700;
    // A key mutated more than once in the attempt is never filled.
    auto rewritten = this->file(InodeId(200007));
    auto txn = engine.createReadWriteTransaction();
    CO_ASSERT_OK(co_await written.store(*txn));
    CO_ASSERT_OK(co_await rewritten.store(*txn));
    CO_ASSERT_OK(co_await txn->clear(rewritten.packKey()));
    rewritten.acl.perm = p700;
    CO_ASSERT_OK(co_await rewritten.store(*txn));
    // Freeze control refreshes so backend read counters measure only this
    // business commit, not background permit maintenance.
    co_await this->stack_.view->stop();
    CO_ASSERT_OK(co_await this->stack_.view->refresh());
    CollectedSamples drained;
    const auto reads = this->directory_.reads.load();
    CO_ASSERT_OK(co_await txn->commit());
    CollectedSamples commitSamples;
    EXPECT_EQ(commitSamples.sum("fdb_total_count_get"), 0);
    EXPECT_EQ(commitSamples.sum("fdb_total_count_snapshot_get"), 0);
    EXPECT_EQ(commitSamples.sum("fdb_total_count_get_range"), 0);
    EXPECT_EQ(commitSamples.sum("fdb_total_count_snapshot_get_range"), 0);
    EXPECT_EQ(source->readonlyTransactions, 0);
    EXPECT_EQ(source->writeTransactions, 1);
    EXPECT_EQ(this->directory_.reads.load(), reads);
    auto hit = co_await this->cached(written.id);
    CO_ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, written);
    EXPECT_FALSE((co_await this->cached(rewritten.id)).has_value());
    EXPECT_EQ(source->readonlyTransactions, 0);
    EXPECT_EQ(source->writeTransactions, 1);
    this->expectFinished();
  }());
}

TYPED_TEST(TestCommitValueCache, SameVersionOverwritesRejectBothCandidatesInEitherFinishOrder) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    using namespace meta_cache_directory;
    using meta_cache_directory::client::KeyPolicy;
    // Use the production directory and validator with two independent caches.
    // Native batching is nondeterministic, so explicitly deliver two distinct
    // completions at the same version. The database contains the later write.
    MetaCache other(*this->stack_.validator, TestCacheConfig(1 << 20, 1));
    MetaKeyPolicy firstPolicy(*this->stack_.metaCache), secondPolicy(other);
    for (bool reverse : {false, true}) {
      auto first = this->file(InodeId(reverse ? 200003 : 200002));
      auto second = first;
      second.acl.perm = p700;
      const auto key = first.packKey();
      const auto bucket = Dependency::point(key).bucket();
      const auto descriptor = this->directory_.descriptorOf(meta_cache_directory::Layout::shardFor(bucket));
      const AttemptId a{Uuid::random(), 1}, b{Uuid::random(), 1};
      auto &directory = this->directory_.engine();
      CO_ASSERT_OK(directory.begin(descriptor.shard, descriptor.instanceId, a, {bucket}, CommitFence::token(1)));
      CO_ASSERT_OK(directory.begin(descriptor.shard, descriptor.instanceId, b, {bucket}, CommitFence::token(2)));
      auto source = this->kvEngine()->createReadWriteTransaction();
      CO_ASSERT_OK(co_await source->set(key, serde::serialize(second.data())));
      CO_ASSERT_OK(co_await source->commit());
      const auto version = source->getCommittedVersion();
      CO_ASSERT_TRUE(version >= 0);
      const KeyPolicy::CommittedValues firstValue{{key, serde::serialize(first.data())}};
      const KeyPolicy::CommittedValues secondValue{{key, serde::serialize(second.data())}};

      const auto &early = reverse ? b : a;
      const auto &late = reverse ? a : b;
      CO_ASSERT_OK(directory.finish(descriptor.instanceId, descriptor.shard, early, uint64_t(version)));
      EXPECT_EQ(this->directory_.word(bucket), kLocked);
      (reverse ? secondPolicy : firstPolicy).committedValues(reverse ? secondValue : firstValue, version);
      // The other registration prevents a hit before the collision is known.
      auto probe = this->kvEngine()->createReadonlyTransaction();
      auto earlyHit = co_await (reverse ? other : *this->stack_.metaCache)
                          .tryInode([&]() -> IReadOnlyTransaction & { return *probe; },
                                    first.id,
                                    [](const Inode &) -> CoTask<bool> { co_return true; });
      EXPECT_FALSE(earlyHit.inode.has_value());
      CO_ASSERT_OK(directory.finish(descriptor.instanceId, descriptor.shard, late, uint64_t(version)));
      EXPECT_EQ(this->directory_.word(bucket), uint64_t(version) + 1);
      // Model delayed local fill on both nodes, after both finishes arrived.
      firstPolicy.committedValues(firstValue, version);
      secondPolicy.committedValues(secondValue, version);
      EXPECT_FALSE((co_await this->cached(first.id)).has_value());
      probe = this->kvEngine()->createReadonlyTransaction();
      EXPECT_FALSE((co_await other.tryInode([&]() -> IReadOnlyTransaction & { return *probe; },
                                            first.id,
                                            [](const Inode &) -> CoTask<bool> { co_return true; }))
                       .inode.has_value());
      // Duplicate notifications cannot raise the threshold a second time.
      CO_ASSERT_OK(directory.finish(descriptor.instanceId, descriptor.shard, a, uint64_t(version)));
      CO_ASSERT_OK(directory.finish(descriptor.instanceId, descriptor.shard, b, uint64_t(version)));
      EXPECT_EQ(this->directory_.word(bucket), uint64_t(version) + 1);

      // A later real snapshot can warm the cache again. Advance even MemKV,
      // whose read version only changes when a write commits.
      auto advance = this->kvEngine()->createReadWriteTransaction();
      CO_ASSERT_OK(co_await advance->set("commit-value-cache-clock", Uuid::random().toHexString()));
      CO_ASSERT_OK(co_await advance->commit());
      auto reader = this->cacheAware_->createReadonlyTransaction();
      auto loaded = co_await Inode::snapshotLoad(*reader, first.id);
      CO_ASSERT_OK(loaded);
      CO_ASSERT_TRUE(loaded->has_value());
      EXPECT_EQ(**loaded, second);
      auto refreshed = co_await this->cached(first.id);
      CO_ASSERT_TRUE(refreshed.has_value());
      EXPECT_EQ(*refreshed, second);
    }
  }());
}

TYPED_TEST(TestCommitValueCache, QualifiedNativeResetDiscardsUncommittedCandidates) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto abandoned = this->file(InodeId(200005));
    const auto committed = this->file(InodeId(200006));
    auto txn = this->cacheAware_->createReadWriteTransaction();
    CO_ASSERT_OK(co_await abandoned.store(*txn));
    if constexpr (std::is_same_v<TypeParam, kv::fdb::DB>) {
      dynamic_cast<kv::FDBTransaction &>(*txn).kv::FDBTransaction::reset();
    } else {
      dynamic_cast<kv::MemTransaction &>(*txn).kv::MemTransaction::reset();
    }
    CO_ASSERT_OK(co_await committed.store(*txn));
    CO_ASSERT_OK(co_await txn->commit());
    EXPECT_FALSE((co_await this->cached(abandoned.id)).has_value());
    auto hit = co_await this->cached(committed.id);
    CO_ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, committed);
    auto direct = this->kvEngine()->createReadonlyTransaction();
    auto missing = co_await Inode::snapshotLoad(*direct, abandoned.id);
    CO_ASSERT_OK(missing);
    EXPECT_FALSE(missing->has_value());
  }());
}

TYPED_TEST(TestCommitValueCache, MaximumVersionCannotAdmitDirectMutations) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto inode = this->file(InodeId(200004));
    MetaKeyPolicy policy(*this->stack_.metaCache);
    policy.committedValues({{inode.packKey(), serde::serialize(inode.data())}}, std::numeric_limits<int64_t>::max());
    EXPECT_FALSE((co_await this->cached(inode.id)).has_value());
  }());
}

// Every validated hit is audited on the reading transaction.
template <typename KV>
class TestCommitValueCacheAudit : public CachedOpTestBase<KV> {};
TYPED_TEST_SUITE(TestCommitValueCacheAudit, CachedOpTestTypes);

// Both nodes blindly overwrite the same few inodes at once, so that the backend
// may commit several payloads at one version, and then read through their
// caches. A payload left valid for a version it does not describe would be
// served, and the audit of that hit would fuse the cache.
TYPED_TEST(TestCommitValueCacheAudit, RacingBlindWritersNeverLeaveAWrongPayloadValid) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr size_t kInodes = 3, kWriters = 8, kRounds = 40;
    auto &local = *this->stack_.metaCache;
    MetaCache remote(*this->stack_.validator, TestCacheConfig(1 << 20, 1), this->kvEngine().get());
    CacheAwareKVEngine remoteEngine(this->kvEngine(), *this->stack_.writer, remote);
    struct Node {
      MetaCache &cache;
      kv::IKVEngine &engine;
    };
    const std::array<Node, 2> nodes{{{local, *this->cacheAware_}, {remote, remoteEngine}}};
    for (const auto &node : nodes) node.cache.setAuditOptions(1.0, 64);
    const auto id = [](size_t index) { return InodeId(210000 + index % kInodes); };

    uint32_t payload = 0;
    auto write = [&](const Node &node, InodeId inode) -> CoTryTask<void> {
      auto value = this->file(inode);
      value.nlink = ++payload;
      auto txn = node.engine.createReadWriteTransaction();
      CO_RETURN_ON_ERROR(co_await value.store(*txn));
      co_return co_await txn->commit();
    };
    CollectedSamples drained;
    for (size_t round = 0; round < kRounds; ++round) {
      std::vector<CoTryTask<void>> writes;
      for (size_t writer = 0; writer < kWriters; ++writer) writes.push_back(write(nodes[writer % 2], id(writer)));
      for (auto &result : co_await folly::coro::collectAllRange(std::move(writes))) CO_ASSERT_OK(result);
      // A collision raises the bound past the colliding version: a snapshot
      // has to be newer than that to be admitted, so move the clock on.
      auto advance = this->kvEngine()->createReadWriteTransaction();
      CO_ASSERT_OK(co_await advance->set("commit-value-cache-clock", Uuid::random().toHexString()));
      CO_ASSERT_OK(co_await advance->commit());
      // Each node now holds the payload of its own last write of every inode,
      // valid only if no other write reached that version or a later one. The
      // second read hits whatever the first one had to reload.
      for (size_t read = 0; read < 2 * kInodes; ++read) {
        for (const auto &node : nodes) {
          auto txn = node.engine.createReadonlyTransaction();
          CO_ASSERT_OK(co_await node.cache.inode(*txn, id(read)));
        }
      }
    }
    CollectedSamples samples;
    EXPECT_GT(samples.audited(), 0);

    // At rest, whatever either node still holds valid is the database value.
    for (size_t index = 0; index < kInodes; ++index) {
      auto txn = this->kvEngine()->createReadonlyTransaction();
      auto stored = co_await Inode::snapshotLoad(*txn, id(index));
      CO_ASSERT_OK(stored);
      CO_ASSERT_TRUE(stored->has_value());
      for (const auto &node : nodes) {
        EXPECT_FALSE(node.cache.auditFused());
        auto probe = node.engine.createReadonlyTransaction();
        auto hit = co_await node.cache.tryInode([&]() -> IReadOnlyTransaction & { return *probe; },
                                                id(index),
                                                [](const Inode &) -> CoTask<bool> { co_return true; });
        if (hit.inode) EXPECT_EQ(*hit.inode, **stored);
      }
    }
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
