#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKVEngine.h"
#include "common/kv/mem/MemTransaction.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/TrackedTransaction.h"
#include "meta_cache_directory/common/ControlStore.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory {
namespace {

using client::ControlView;
using client::KeyPolicy;
using client::Writer;
using test::fakeDescriptor;

// The whole control plane and write path over MemKV: the same control
// records, versionstamp floors and write conflict barriers as on FDB, so the
// cache protocol can be exercised wherever a meta server runs on MemKV.
class TestControlStoreMemKV : public ::testing::Test {
 protected:
  kv::MemKVEngine engine_;
};

TEST(TestControlStoreTimingDeathTest, RejectsShortClockMarginIncludingFractionalNanoseconds) {
  kv::MemKVEngine engine;
  EXPECT_DEATH((void)ControlStore::forTesting(engine, 5_s, 7499999999_ns), "1.5 times");
  EXPECT_DEATH((void)ControlStore::forTesting(engine, 3_ns, 4_ns), "1.5 times");
}

TEST_F(TestControlStoreMemKV, AcceptsExactClockMarginAndRoundsUpFractionalNanoseconds) {
  EXPECT_EQ(kPermitTTL, 5_s);
  EXPECT_EQ(kTransitionWait, 7500_ms);
  ControlStore production(engine_);
  auto exact = ControlStore::forTesting(engine_, 5_s, 7500_ms);
  auto rounded = ControlStore::forTesting(engine_, 3_ns, 5_ns);
  EXPECT_EQ(production.permitTTL(), exact.permitTTL());
  EXPECT_EQ(rounded.permitTTL(), 3_ns);
}

TEST_F(TestControlStoreMemKV, ActivationAndRetirementKeepSafetyWaitsOutsidePolling) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr auto wait = 1_s;
    auto store = ControlStore::forTesting(engine_, 0_ns, wait);
    const auto descriptor = fakeDescriptor();
    CO_ASSERT_OK(co_await publishWriteOnly(store, descriptor));
    ControlStore::Activation activation(descriptor);
    auto activating = co_await store.tryActivate(activation);
    CO_ASSERT_OK(activating);
    CO_ASSERT_FALSE(activating->has_value());
    auto record = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(record);
    EXPECT_EQ(record->value().mode, Control::Mode::WriteOnly);

    // Polling returns during the wait; it does not publish ACTIVE or restart
    // the deadline. Another control read can proceed in the same coroutine.
    activating = co_await store.tryActivate(activation);
    CO_ASSERT_OK(activating);
    CO_ASSERT_FALSE(activating->has_value());
    co_await waitTransition(BootClock::now(), wait);
    activating = co_await store.tryActivate(activation);
    CO_ASSERT_OK(activating);
    CO_ASSERT_TRUE(activating->has_value());
    EXPECT_EQ(activating->value().mode, Control::Mode::Active);
    EXPECT_GT(activating->value().floorVersion, 0);

    ControlStore::Retirement retirement(descriptor);
    auto retiring = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(retiring);
    EXPECT_FALSE(*retiring);
    record = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(record);
    EXPECT_EQ(record->value().mode, Control::Mode::Drain);
    retiring = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(retiring);
    EXPECT_FALSE(*retiring);
    co_await waitTransition(BootClock::now(), wait);
    retiring = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(retiring);
    EXPECT_TRUE(*retiring);
    record = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(record);
    EXPECT_EQ(record->value().mode, Control::Mode::Bypass);
  }());
}

TEST_F(TestControlStoreMemKV, ActivationCannotReviveAnInstanceRetiredDuringItsWait) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr auto wait = 1_s;
    auto store = ControlStore::forTesting(engine_, 0_ns, wait);
    const auto descriptor = fakeDescriptor();
    CO_ASSERT_OK(co_await publishWriteOnly(store, descriptor));
    ControlStore::Activation activation(descriptor);
    auto pending = co_await store.tryActivate(activation);
    CO_ASSERT_OK(pending);
    CO_ASSERT_FALSE(pending->has_value());
    CO_ASSERT_OK(co_await store.drain(descriptor));
    co_await waitTransition(BootClock::now(), wait);
    CO_ASSERT_ERROR(co_await store.tryActivate(activation), StatusCode::kInvalidArg);
    auto record = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(record);
    EXPECT_EQ(record->value().mode, Control::Mode::Bypass);
  }());
}

TEST_F(TestControlStoreMemKV, RetirementAcceptsReplacementDuringItsWaitWithoutDrainingIt) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto immediate = ControlStore::forTesting(engine_);
    auto store = ControlStore::forTesting(engine_, 0_ns, 1_s);
    const auto descriptor = fakeDescriptor();
    CO_ASSERT_OK(co_await activate(immediate, descriptor));
    ControlStore::Retirement retirement(descriptor);
    auto pending = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(pending);
    CO_ASSERT_FALSE(*pending);

    // The independent helper represents a controller whose safety wait has
    // already elapsed. Retirement of the old instance must leave its successor.
    CO_ASSERT_OK(co_await immediate.deactivate(descriptor));
    const auto replacement = fakeDescriptor();
    CO_ASSERT_OK(co_await activate(immediate, replacement));
    auto retired = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(retired);
    EXPECT_TRUE(*retired);
    auto record = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(record);
    EXPECT_EQ(record->value().descriptor, replacement);
    EXPECT_EQ(record->value().mode, Control::Mode::Active);
  }());
}

TEST_F(TestControlStoreMemKV, LifecycleFencesBusinessWritesOnMemKV) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_);
    const auto desc = fakeDescriptor();
    auto missing = co_await store.read(desc.shard);
    CO_ASSERT_OK(missing);
    CO_ASSERT_FALSE(missing->has_value());

    auto active = co_await activate(store, desc);
    CO_ASSERT_OK(active);
    EXPECT_EQ(active->mode, Control::Mode::Active);
    EXPECT_EQ(active->descriptor, desc);
    // The floor is the MemKV commit version written through the versionstamp.
    EXPECT_GT(active->floorVersion, 0);
    EXPECT_LE(int64_t(active->floorVersion), engine_.getKV().version());
    auto again = co_await activate(store, desc);
    CO_ASSERT_OK(again);
    EXPECT_EQ(again->floorVersion, active->floorVersion);

    // A business write that declared the shard's lifecycle fence before the
    // retirement is rejected by it, exactly as on FDB.
    auto delayed = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await delayed->addReadConflict(ControlKeys::control(desc.shard)));
    CO_ASSERT_OK(co_await delayed->getReadVersion());
    CO_ASSERT_OK(co_await delayed->set("unittest.memkv.business", "late"));
    auto draining = co_await store.drain(desc);
    CO_ASSERT_OK(draining);
    EXPECT_EQ(draining->mode, Control::Mode::Drain);
    EXPECT_EQ(draining->floorVersion, active->floorVersion);
    auto bypass = co_await store.deactivate(desc);
    CO_ASSERT_OK(bypass);
    EXPECT_EQ(bypass->mode, Control::Mode::Bypass);
    CO_ASSERT_ERROR(co_await delayed->commit(), TransactionCode::kConflict);
    CO_ASSERT_ERROR(co_await activate(store, desc), StatusCode::kInvalidArg);

    const auto replacement = fakeDescriptor();
    auto next = co_await activate(store, replacement);
    CO_ASSERT_OK(next);
    EXPECT_GT(next->floorVersion, active->floorVersion);
  }());
}

TEST_F(TestControlStoreMemKV, TokenBarrierAndUnconfirmedRetirementFenceOnMemKV) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_);
    const auto desc = fakeDescriptor();
    CO_ASSERT_OK(co_await activate(store, desc));

    auto affected = engine_.createReadWriteTransaction();
    auto unaffected = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await affected->addReadConflict(ControlKeys::fence(7)));
    CO_ASSERT_OK(co_await unaffected->addReadConflict(ControlKeys::fence(8)));
    CO_ASSERT_OK(co_await affected->getReadVersion());
    CO_ASSERT_OK(co_await unaffected->getReadVersion());
    CO_ASSERT_OK(co_await affected->set("unittest.memkv.affected", "x"));
    CO_ASSERT_OK(co_await unaffected->set("unittest.memkv.unaffected", "x"));
    const std::array<uint32_t, 1> tokens{7};
    auto bound = co_await store.fenceTokens(tokens);
    CO_ASSERT_OK(bound);
    EXPECT_GT(*bound, 0);
    CO_ASSERT_ERROR(co_await affected->commit(), TransactionCode::kConflict);
    CO_ASSERT_OK(co_await unaffected->commit());

    // An activation that read absence but has not committed yet is fenced by
    // the retirement barrier even though the record itself did not change.
    const auto unconfirmed = fakeDescriptor();
    const auto controlKey = ControlKeys::control(unconfirmed.shard);
    auto late = engine_.createReadWriteTransaction();
    auto current = co_await late->get(controlKey);
    CO_ASSERT_OK(current);
    CO_ASSERT_TRUE(current->has_value());  // desc's ACTIVE record
    CO_ASSERT_OK(co_await late->set(controlKey, "late-activation"));
    CO_ASSERT_OK(co_await store.retireUnconfirmed(unconfirmed));
    CO_ASSERT_ERROR(co_await late->commit(), TransactionCode::kConflict);
    auto stillLive = co_await store.read(desc.shard);
    CO_ASSERT_OK(stillLive);
    EXPECT_EQ(stillLive->value().mode, Control::Mode::Active);
    CO_ASSERT_OK(co_await store.retireUnconfirmed(desc));
    auto retired = co_await store.read(desc.shard);
    CO_ASSERT_OK(retired);
    EXPECT_EQ(retired->value().mode, Control::Mode::Bypass);
  }());
}

// Keys under `tracked/` (pinned to shard 0) and DENT keys (see metaKey()) are
// cached; everything else is not.
class TrackedPolicy final : public KeyPolicy {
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
  bool cacheCommits(std::string_view key) const noexcept override {
    return key.starts_with("tracked/") || kv::IReadWriteTransaction::isMetadataKey(key);
  }
  void committedValues(CommittedValues values, int64_t) const noexcept override { filled.push_back(std::move(values)); }
  mutable std::vector<String> committedKeys;
  mutable std::vector<CommittedValues> filled;
};

TEST_F(TestControlStoreMemKV, CommitValueCacheNeedsSupportingDirectoriesForEveryTouchedShard) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    test::AllShardsDirectory directory;
    auto modern = directory.descriptorOf(0);
    auto legacy = directory.descriptorOf(1);
    legacy.commitValueCache = false;
    CO_ASSERT_OK(co_await activate(store, modern));
    CO_ASSERT_OK(co_await activate(store, legacy));
    // Shard 2 stays BYPASS. A supporting directory that is not ACTIVE yet does
    // not qualify either: an unregistered writer may still share the version
    // of its activation, which becomes the floor validation accepts.
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptorOf(3)));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    EXPECT_FALSE(Writer::Attempt{}.allowsCommitValueCache());
    const auto supported = inShard(Dependency::point("modern"), 0);
    const auto old = inShard(Dependency::point("legacy"), 1);
    const auto bypass = inShard(Dependency::point("bypass"), 2);
    const auto writeOnly = inShard(Dependency::point("write-only"), 3);
    const std::vector<std::pair<std::vector<Dependency>, bool>> cases{{{supported}, true},
                                                                      {{old}, false},
                                                                      {{supported, old}, false},
                                                                      {{supported, bypass}, false},
                                                                      {{bypass}, false},
                                                                      {{writeOnly}, false},
                                                                      {{supported, writeOnly}, false},
                                                                      {{}, false}};
    for (const auto &[dependencies, allowed] : cases) {
      auto txn = engine_.createReadWriteTransaction();
      auto attempt = co_await writer.prepare(*txn, dependencies);
      CO_ASSERT_OK(attempt);
      EXPECT_EQ(attempt->allowsCommitValueCache(), allowed);
      co_await writer.abandon(std::move(*attempt));
    }
    co_await writer.stop();
  }());
}

// MemKV applies versionstamped changes after the plain ones, whatever their
// order, and its tracked transactions record the same values as on FDB: only
// INOD/DENT keys written once through set()/clear().
TEST_F(TestControlStoreMemKV, TrackedMemTransactionRecordsOnlyKnownFinalValues) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TrackedPolicy policy;
    const auto single = metaKey("single"), removed = metaKey("removed");
    const auto rewritten = metaKey("rewritten"), recleared = metaKey("recleared");
    const String stamp(10, '\xff');

    auto txn = client::trackTransaction(engine_.createReadWriteTransaction(), writer, policy);
    CO_ASSERT_OK(co_await txn->set(single, "value"));
    CO_ASSERT_OK(co_await txn->clear(removed));
    CO_ASSERT_OK(co_await txn->set(rewritten, "first"));
    CO_ASSERT_OK(co_await txn->set(rewritten, "final"));
    CO_ASSERT_OK(co_await txn->set(recleared, "discarded"));
    CO_ASSERT_OK(co_await txn->clear(recleared));
    CO_ASSERT_OK(co_await txn->set("tracked/other", "not INOD/DENT"));
    CO_ASSERT_OK(co_await txn->set("plain", "untracked"));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_EQ(policy.filled.size(), 1);
    EXPECT_EQ(policy.filled.front(), (KeyPolicy::CommittedValues{{single, "value"}, {removed, std::nullopt}}));

    // A versionstamped value of the key leaves its final value unknown.
    txn->reset();
    CO_ASSERT_OK(co_await txn->setVersionstampedValue(single, stamp, 0));
    CO_ASSERT_OK(co_await txn->set(single, "candidate"));
    CO_ASSERT_OK(co_await txn->commit());
    EXPECT_EQ(policy.filled.size(), 1);
    // A versionstamped key never resolves to INOD/DENT and leaves it known.
    txn->reset();
    CO_ASSERT_OK(co_await txn->set(single, "candidate"));
    CO_ASSERT_OK(co_await txn->setVersionstampedKey("plain/" + stamp, 6, "value"));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_EQ(policy.filled.size(), 2);
    EXPECT_EQ(policy.filled.back(), (KeyPolicy::CommittedValues{{single, "candidate"}}));

    // A reset abandons what the attempt recorded.
    txn->reset();
    CO_ASSERT_OK(co_await txn->set(removed, "abandoned"));
    txn->reset();
    CO_ASSERT_OK(co_await txn->set(single, "after-reset"));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_EQ(policy.filled.size(), 3);
    EXPECT_EQ(policy.filled.back(), (KeyPolicy::CommittedValues{{single, "after-reset"}}));

    // The committed state matches what was reported.
    auto check = engine_.createReadonlyTransaction();
    auto value = co_await check->snapshotGet(single);
    CO_ASSERT_OK(value);
    EXPECT_EQ(*value, std::optional<String>("after-reset"));
    auto absent = co_await check->snapshotGet(removed);
    CO_ASSERT_OK(absent);
    EXPECT_FALSE(absent->has_value());
    co_await writer.stop();
  }());
}

// Every commit ends the attempt, with or without tracked writes: until reset,
// the transaction refuses reads, writes and another commit, and its cached
// read version is not served either.
TEST_F(TestControlStoreMemKV, CommitEndsTheAttemptUntilReset) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    TrackedPolicy policy;
    const auto known = metaKey("known");

    auto txn = client::trackTransaction(engine_.createReadWriteTransaction(), writer, policy);
    for (bool tracked : {false, true}) {
      CO_ASSERT_OK(co_await txn->getReadVersion());
      CO_ASSERT_OK(co_await txn->set(tracked ? known : String("plain"), "value"));
      CO_ASSERT_OK(co_await txn->commit());
      EXPECT_EQ(directory.beginCalls, tracked ? 1 : 0);
      EXPECT_GT(txn->getCommittedVersion(), 0);
      EXPECT_FALSE(txn->cacheUsable());
      CO_ASSERT_ERROR(co_await txn->getReadVersion(), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn->get(known), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn->snapshotGetNoFill(known), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn->set(known, "reused"), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn->clear(known), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn->commit(), StatusCode::kInvalidArg);
      EXPECT_EQ(directory.beginCalls, tracked ? 1 : 0);  // the refused write registered nothing
      txn->reset();
      EXPECT_TRUE(txn->cacheUsable());
    }
    CO_ASSERT_EQ(policy.filled.size(), 1);
    EXPECT_EQ(policy.filled.back(), (KeyPolicy::CommittedValues{{known, "value"}}));

    // The next attempt starts clean.
    CO_ASSERT_OK(co_await txn->set(known, "after-reset"));
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_EQ(policy.filled.size(), 2);
    EXPECT_EQ(policy.filled.back(), (KeyPolicy::CommittedValues{{known, "after-reset"}}));
    co_await writer.stop();
  }());
}

TEST_F(TestControlStoreMemKV, TrackedMemTransactionRegistersAndPublishesVersions) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 5_s, 10_s);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    CO_ASSERT_TRUE(view.readPermit(0));
    Writer writer(directory, view);
    TrackedPolicy policy;

    auto tracked = client::trackTransaction(engine_.createReadWriteTransaction(), writer, policy);
    CO_ASSERT_TRUE(tracked);
    EXPECT_TRUE(dynamic_cast<client::TrackedTransaction<kv::MemTransaction> *>(tracked.get()));
    CO_ASSERT_OK(co_await tracked->set("plain", "value"));
    CO_ASSERT_OK(co_await tracked->commit());
    EXPECT_EQ(directory.beginCalls, 0);

    const String key = "tracked/key";
    const auto bucket = inShard(Dependency::point(key)).bucket();
    auto txn = client::trackTransaction(engine_.createReadWriteTransaction(), writer, policy);
    CO_ASSERT_OK(co_await txn->set(key, "value"));
    CO_ASSERT_OK(co_await txn->commit());
    EXPECT_EQ(directory.beginCalls, 1);
    EXPECT_EQ(policy.committedKeys, std::vector<String>{key});

    EXPECT_EQ(directory.word(bucket), uint64_t(txn->getCommittedVersion()));
    EXPECT_GT(txn->getCommittedVersion(), 0);

    // A reset (MemKV's native retry path) drops the recorded write set.
    auto retried = client::trackTransaction(engine_.createReadWriteTransaction(), writer, policy);
    CO_ASSERT_OK(co_await retried->set(key, "abandoned"));
    retried->reset();
    CO_ASSERT_OK(co_await retried->set("plain", "again"));
    CO_ASSERT_OK(co_await retried->commit());
    EXPECT_EQ(directory.beginCalls, 1);
    co_await writer.stop();
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory
