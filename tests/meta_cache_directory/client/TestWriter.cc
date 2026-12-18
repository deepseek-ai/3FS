#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <utility>

#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/client/Writer.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta_cache_directory/common/ControlFaults.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/WriterTestHelpers.h"

namespace hf3fs::meta_cache_directory::test {
using client::ControlView;
using client::Writer;
namespace {
class TestMetaCacheDirectoryWriter : public CacheFDBTestBase {
 protected:
  String prefix() { return "unittest.cache-writer." + Uuid::random().toHexString() + "/"; }
  // Permits are the only authorization source: refresh once after setup.
  static CoTask<void> refresh(ControlView &permits) { CO_ASSERT_OK(co_await permits.refresh()); }
};

// Routes each shard to its own in-memory directory so one commit can register
// on several shards; the ItemwiseDirectory batch forms issue one call per item.
class TwoShardDirectory final : public ItemwiseDirectory {
 public:
  TwoShardDirectory()
      : first_(std::make_unique<MemoryDirectory>(0)),
        second_(std::make_unique<MemoryDirectory>(1)) {}
  CoTryTask<Void> begin(const ShardDescriptor &descriptor,
                        const AttemptId &attempt,
                        const std::vector<uint64_t> &buckets,
                        const CommitFence &commitFence) override {
    co_return co_await pick(descriptor).begin(descriptor, attempt, buckets, commitFence);
  }
  CoTryTask<Void> finish(const ShardDescriptor &descriptor,
                         const AttemptId &attempt,
                         std::optional<uint64_t> upperBound) override {
    co_return co_await pick(descriptor).finish(descriptor, attempt, upperBound);
  }
  CoTryTask<std::vector<uint64_t>> read(const ShardDescriptor &descriptor, std::vector<uint64_t> buckets) override {
    co_return co_await pick(descriptor).read(descriptor, std::move(buckets));
  }
  CoTryTask<Void> probe(const ShardDescriptor &descriptor) override {
    co_return co_await pick(descriptor).probe(descriptor);
  }
  MemoryDirectory &pick(const ShardDescriptor &descriptor) { return descriptor.shard == 0 ? *first_ : *second_; }
  std::unique_ptr<MemoryDirectory> first_, second_;
};

// Records declared conflicts and can supply an artificial version for bound
// validation. Artificial versions are used only for attempts never committed.
class ObservedTransaction final : public kv::FDBTransaction {
 public:
  using kv::FDBTransaction::FDBTransaction;
  std::optional<int64_t> readVersionOverride;
  std::vector<String> readConflicts;
  CoTryTask<int64_t> getReadVersion() override {
    if (readVersionOverride) co_return *readVersionOverride;
    co_return co_await kv::FDBTransaction::getReadVersion();
  }
  CoTryTask<void> addReadConflict(std::string_view key) override {
    readConflicts.emplace_back(key);
    co_return co_await kv::FDBTransaction::addReadConflict(key);
  }
};

TEST_F(TestMetaCacheDirectoryWriter, RegistrationPrecedesCommitAndFinishPublishesBeforeReturn) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto name = prefix();
    MemoryDirectory directory;
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer writer(directory, permits);
    const std::array deps{inShard(Dependency::point("child")),
                          inShard(Dependency::prefix("parent/")),
                          inShard(Dependency::point("child"))};
    kv::FDBTransaction tx{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await tx.set(name + "business", "value"));
    auto result = co_await commitWith(writer, tx, deps);
    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
    EXPECT_TRUE(result.commitStatus.isOK());
    CO_ASSERT_TRUE(result.version);
    const auto buckets = Dependency::buckets(deps);
    EXPECT_EQ(directory.beginCalls, 1);
    EXPECT_EQ(directory.reads, 0);
    EXPECT_EQ(directory.finishCalls, 1);
    for (auto bucket : buckets) EXPECT_EQ(directory.word(bucket), *result.version);
    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, BypassDoesNotContactDirectoryAndMissingPermitIsRetryable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    directory.unavailable = true;
    ControlView permits(store);
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    {
      kv::FDBTransaction tx{kv::fdb::Transaction(db_)};
      CO_ASSERT_OK(co_await tx.set(name + "data", "yes"));
      auto refused = co_await commitWith(writer, tx, deps);
      EXPECT_EQ(refused.outcome, CommitOutcome::NoEffect);
      EXPECT_EQ(refused.commitStatus.code(), TransactionCode::kRetryable);
    }
    co_await refresh(permits);
    kv::FDBTransaction tx{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await tx.set(name + "data", "yes"));
    EXPECT_EQ((co_await commitWith(writer, tx, deps)).outcome, CommitOutcome::Committed);
    EXPECT_EQ(directory.beginCalls, 0);

    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, ConflictPreservesPriorVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    auto bucket = deps[0].bucket();
    directory.setWord(bucket, 17);
    kv::FDBTransaction old{kv::fdb::Transaction(db_)}, newer{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await old.get(name + "key"));
    CO_ASSERT_OK(co_await newer.set(name + "key", "new"));
    CO_ASSERT_OK(co_await newer.commit());
    CO_ASSERT_OK(co_await old.set(name + "key", "old"));
    auto result = co_await commitWith(writer, old, deps);
    EXPECT_EQ(result.commitStatus.code(), TransactionCode::kConflict);
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);

    EXPECT_EQ(directory.word(bucket), 17);
    EXPECT_FALSE(directory.lastUpperBound);
    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, LostBeginAckCancelsBusinessAndClosesRegistration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    auto bucket = deps[0].bucket();
    directory.loseBeginReply = true;
    kv::FDBTransaction tx{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await tx.set(name + "data", "must not commit"));
    auto result = co_await commitWith(writer, tx, deps);
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
    EXPECT_EQ(result.commitStatus.code(), RPCCode::kTimeout);
    EXPECT_EQ(directory.finishCalls, 1);
    EXPECT_FALSE(directory.lastUpperBound);
    EXPECT_EQ(directory.word(bucket), 0);
    kv::FDBTransaction read{kv::fdb::Transaction(db_)};
    auto value = co_await read.get(name + "data");
    CO_ASSERT_OK(value);
    EXPECT_FALSE(*value);
    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, LostFinishAckNeverReleasesAnotherWriter) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    auto bucket = deps[0].bucket();
    AttemptId other{Uuid::random(), 1};
    CO_ASSERT_OK(co_await directory.begin(directory.descriptor, other, {bucket}, CommitFence::token(0)));
    kv::FDBTransaction tx{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await tx.set(name + "data", "yes"));
    directory.loseFinishReply = true;
    auto result = co_await commitWith(writer, tx, deps);
    co_await writer.stop();
    // A lost reply does not schedule another finish or release the other writer.
    EXPECT_EQ(directory.finishCalls, 1);
    EXPECT_EQ(directory.word(bucket), kLocked);
    CO_ASSERT_OK(co_await directory.finish(directory.descriptor, other, std::nullopt));
    EXPECT_EQ(directory.word(bucket), *result.version);
    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, UnknownCommitIsFencedAndTheBarrierRejectsLateWriters) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    auto bucket = deps[0].bucket();
    kv::FDBTransaction late{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await late.getReadVersion());
    CO_ASSERT_OK(co_await late.set(name + "late", "must conflict"));
    ControlFaults faults;
    faults.loseCommitReply = true;
    FaultTransaction tx{kv::fdb::Transaction(db_), faults};
    CO_ASSERT_OK(co_await tx.set(name + "data", "yes"));
    auto result = co_await commitWith(writer, tx, deps);
    EXPECT_EQ(result.outcome, CommitOutcome::Unknown);
    EXPECT_EQ(directory.lastCommitFence.kind, CommitFence::Kind::Token);
    CO_ASSERT_OK(co_await late.addReadConflict(ControlKeys::fence(directory.lastCommitFence.value)));
    EXPECT_EQ(directory.word(bucket), kLocked);

    EXPECT_EQ(directory.finishCalls, 0);
    CO_ASSERT_OK(co_await directory.recover(store));
    EXPECT_GE(directory.word(bucket), uint64_t(tx.getCommittedVersion()));
    EXPECT_NE(directory.word(bucket), kLocked);
    CO_ASSERT_ERROR(co_await late.commit(), TransactionCode::kConflict);
    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, BatchRegistersEveryShardAndHonorsPerShardFailures) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    TwoShardDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.first_->descriptor));
    CO_ASSERT_OK(co_await activate(store, directory.second_->descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer writer(directory, permits);
    const auto zero = inShard(Dependency::point("zero"), 0);
    const auto one = inShard(Dependency::point("one"), 1);
    std::array deps{zero, one};

    ObservedTransaction first{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await first.set(name + "business", "both"));
    auto committed = co_await commitWith(writer, first, deps);
    EXPECT_EQ(committed.outcome, CommitOutcome::Committed);
    CO_ASSERT_TRUE(committed.version);
    // Both shards were registered with the same recovery token before commit.
    EXPECT_EQ(directory.first_->lastCommitFence, directory.second_->lastCommitFence);
    EXPECT_EQ(directory.first_->lastCommitFence.kind, CommitFence::Kind::Token);
    EXPECT_LT(directory.first_->lastCommitFence.value, kFenceTokenCount);
    EXPECT_EQ(first.readConflicts,
              (std::vector<String>{ControlKeys::control(0),
                                   ControlKeys::control(1),
                                   ControlKeys::fence(directory.first_->lastCommitFence.value)}));

    EXPECT_EQ(directory.first_->word(zero.bucket()), *committed.version);
    EXPECT_EQ(directory.second_->word(one.bucket()), *committed.version);

    // One failing shard cancels the business commit; the successful registration
    // is closed with no bound and cannot regress the published version.
    // Refresh the permit before exercising the per-shard RPC failure.
    co_await refresh(permits);
    directory.second_->unavailable = true;
    kv::FDBTransaction second{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await second.set(name + "business2", "must not commit"));
    auto rejected = co_await commitWith(writer, second, deps);
    EXPECT_EQ(rejected.outcome, CommitOutcome::NoEffect);
    EXPECT_EQ(rejected.commitStatus.code(), RPCCode::kTimeout);
    directory.second_->unavailable = false;

    EXPECT_EQ(directory.first_->word(zero.bucket()), *committed.version);
    EXPECT_EQ(directory.second_->word(one.bucket()), *committed.version);
    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, VersionFenceIsSharedAcrossShardsAndFrozenAcrossHotUpdates) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    TwoShardDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.first_->descriptor));
    CO_ASSERT_OK(co_await activate(store, directory.second_->descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer::Config config;
    constexpr uint64_t gap = 5000000;
    config.set_max_write_transaction_life_versions(gap);
    Writer writer(directory, permits, config);
    std::array deps{inShard(Dependency::point("zero"), 0), inShard(Dependency::point("one"), 1)};
    ObservedTransaction tx{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await tx.set(prefix(), "value"));
    auto readVersion = co_await tx.getReadVersion();
    CO_ASSERT_OK(readVersion);
    // A reload between the individual begin calls must not split this attempt
    // across two recovery modes or change its recovery fence.
    directory.first_->afterBegin = [&] { config.set_max_write_transaction_life_versions(0); };
    auto result = co_await commitWith(writer, tx, deps);
    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
    EXPECT_EQ(directory.first_->lastCommitFence, CommitFence::version(uint64_t(*readVersion) + gap));
    EXPECT_EQ(directory.second_->lastCommitFence, directory.first_->lastCommitFence);
    EXPECT_EQ(tx.readConflicts, (std::vector<String>{ControlKeys::control(0), ControlKeys::control(1)}));

    // A known successful commit publishes its actual version immediately.
    EXPECT_EQ(directory.first_->lastUpperBound, result.version);
    EXPECT_EQ(directory.second_->lastUpperBound, result.version);

    directory.first_->afterBegin = {};
    ObservedTransaction next{kv::fdb::Transaction(db_)};
    auto prepared = co_await writer.prepare(next, deps);
    CO_ASSERT_OK(prepared);
    EXPECT_EQ(directory.first_->lastCommitFence.kind, CommitFence::Kind::Token);
    EXPECT_EQ(directory.second_->lastCommitFence, directory.first_->lastCommitFence);
    EXPECT_EQ(next.readConflicts.size(), 3);
    co_await writer.abandon(std::move(*prepared));
    co_await writer.stop();
  }());
}

TEST_F(TestMetaCacheDirectoryWriter, VersionBoundRejectsOverflowBeforeRegistration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView permits(store);
    co_await refresh(permits);
    Writer::Config config;
    config.set_max_write_transaction_life_versions(11);
    Writer writer(directory, permits, config);
    std::array deps{inShard(Dependency::point("key"))};
    ObservedTransaction tx{kv::fdb::Transaction(db_)};
    tx.readVersionOverride = std::numeric_limits<int64_t>::max() - 10;
    CO_ASSERT_ERROR(co_await writer.prepare(tx, deps), StatusCode::kInvalidArg);
    EXPECT_EQ(directory.beginCalls, 0);
    EXPECT_TRUE(tx.readConflicts.empty());

    config.set_max_write_transaction_life_versions(UINT64_MAX);
    tx.readVersionOverride = 1;
    CO_ASSERT_ERROR(co_await writer.prepare(tx, deps), StatusCode::kInvalidArg);
    EXPECT_EQ(directory.beginCalls, 0);

    // The largest representable FDB version itself remains valid.
    config.set_max_write_transaction_life_versions(10);
    tx.readVersionOverride = std::numeric_limits<int64_t>::max() - 10;
    auto prepared = co_await writer.prepare(tx, deps);
    CO_ASSERT_OK(prepared);
    EXPECT_EQ(directory.lastCommitFence, CommitFence::version(std::numeric_limits<int64_t>::max()));
    co_await writer.abandon(std::move(*prepared));
    co_await writer.stop();
  }());
}
}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
