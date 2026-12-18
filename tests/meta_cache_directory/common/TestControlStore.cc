#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/utils/Uuid.h"
#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/common/ControlStore.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta_cache_directory/common/ControlFaults.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory {
namespace {

using test::fakeDescriptor;

class TestControlStore : public CacheFDBTestBase {};

TEST_F(TestControlStore, LifecycleAndActivationVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const String prefix(kControlPrefix);
    auto store = ControlStore::forTesting(db_);
    const auto desc = fakeDescriptor();
    auto missing = co_await store.read(desc.shard);
    CO_ASSERT_OK(missing);
    CO_ASSERT_FALSE(missing->has_value());

    auto active = co_await activate(store, desc);
    CO_ASSERT_OK(active);
    EXPECT_EQ(active->mode, Control::Mode::Active);
    EXPECT_GT(active->floorVersion, 0);
    auto again = co_await activate(store, desc);
    CO_ASSERT_OK(again);
    EXPECT_EQ(again->floorVersion, active->floorVersion);
    EXPECT_EQ(again->descriptor, desc);
    CO_ASSERT_ERROR(co_await activate(store, fakeDescriptor()), StatusCode::kInvalidArg);
    CO_ASSERT_ERROR(co_await store.deactivate(desc), StatusCode::kInvalidArg);

    kv::FDBTransaction delayed{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await delayed.addReadConflict(ControlKeys::control(0)));
    CO_ASSERT_OK(co_await delayed.getReadVersion());
    CO_ASSERT_OK(co_await delayed.addWriteConflictRange(prefix + "test-output", prefix + "test-output0"));
    auto draining = co_await store.drain(desc);
    CO_ASSERT_OK(draining);
    EXPECT_EQ(draining->mode, Control::Mode::Drain);
    EXPECT_EQ(draining->floorVersion, active->floorVersion);
    // No permit is issued by this fixture, so an explicit zero wait is safe here.
    auto bypass = co_await store.deactivate(desc);
    CO_ASSERT_OK(bypass);
    EXPECT_EQ(bypass->mode, Control::Mode::Bypass);
    CO_ASSERT_ERROR(co_await delayed.commit(), TransactionCode::kConflict);
    CO_ASSERT_OK(co_await store.deactivate(desc));
    CO_ASSERT_ERROR(co_await activate(store, desc), StatusCode::kInvalidArg);

    const auto replacement = fakeDescriptor();
    auto next = co_await activate(store, replacement);
    CO_ASSERT_OK(next);
    EXPECT_GT(next->floorVersion, active->floorVersion);
    EXPECT_EQ(next->descriptor, replacement);
    CO_ASSERT_ERROR(co_await store.drain(desc), StatusCode::kInvalidArg);
  }());
}

TEST_F(TestControlStore, InstallRequiresBypassAtFixedBaselineAndSupersededCandidatesRetire) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_);
    ControlStore::Startup first{fakeDescriptor()}, second{fakeDescriptor()}, third{fakeDescriptor()};
    auto installed = co_await store.tryInstall(first);
    CO_ASSERT_OK(installed);
    EXPECT_FALSE(installed->has_value());
    auto record = co_await store.read(first.descriptor.shard);
    CO_ASSERT_OK(record);
    CO_ASSERT_TRUE(record->has_value());
    EXPECT_EQ(record->value().descriptor, first.descriptor);
    EXPECT_EQ(record->value().mode, Control::Mode::WriteOnly);
    // An absent record is the baseline of the first candidate.
    EXPECT_EQ(first.baseInstance, Uuid::zero());
    // Lost response: the same context confirms without a second install.
    installed = co_await store.tryInstall(first);
    CO_ASSERT_OK(installed);
    EXPECT_FALSE(installed->has_value());
    CO_ASSERT_OK(co_await store.activate(first.descriptor));

    // Both newcomers fix the same baseline; either may retire the old instance.
    auto wait = co_await store.tryInstall(second);
    CO_ASSERT_OK(wait);
    CO_ASSERT_TRUE(wait->has_value());
    EXPECT_EQ(wait->value().descriptor, first.descriptor);
    EXPECT_EQ(second.baseInstance, first.descriptor.instanceId);
    auto drained = co_await store.drain(first.descriptor);
    CO_ASSERT_OK(drained);
    EXPECT_EQ(drained->mode, Control::Mode::Drain);
    EXPECT_EQ(drained->descriptor, first.descriptor);
    CO_ASSERT_OK(co_await store.deactivate(first.descriptor));
    auto bypassed = co_await store.tryInstall(third);
    CO_ASSERT_OK(bypassed);
    EXPECT_FALSE(bypassed->has_value());
    record = co_await store.read(third.descriptor.shard);
    CO_ASSERT_OK(record);
    CO_ASSERT_TRUE(record->has_value());
    EXPECT_EQ(record->value().descriptor, third.descriptor);
    // The loser sees another instance than its baseline and retires for good.
    CO_ASSERT_ERROR(co_await store.tryInstall(second), StatusCode::kInvalidArg);
    EXPECT_TRUE(second.retired);
    CO_ASSERT_ERROR(co_await store.tryInstall(second), StatusCode::kInvalidArg);
    // The retired first instance cannot reinstall at its stale baseline either.
    CO_ASSERT_ERROR(co_await store.tryInstall(first), StatusCode::kInvalidArg);
    CO_ASSERT_OK(co_await store.activate(third.descriptor));
    CO_ASSERT_OK(co_await store.retireUnconfirmed(third.descriptor));
    auto after = co_await store.read(0);
    CO_ASSERT_OK(after);
    EXPECT_EQ(after->value().mode, Control::Mode::Bypass);
    EXPECT_EQ(after->value().descriptor, third.descriptor);
    // After retiring, the same install request can never match again.
    CO_ASSERT_ERROR(co_await store.tryInstall(third), StatusCode::kInvalidArg);
    EXPECT_TRUE(third.retired);
  }());
}

TEST_F(TestControlStore, WriteOnlyRetiresInOneStepAndKeepsIdentity) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_);
    ControlStore::Startup old{fakeDescriptor()}, replacement{fakeDescriptor()};
    CO_ASSERT_OK(co_await store.tryInstall(old));
    // WRITE_ONLY never issued cache-read permits: drain() goes straight to BYPASS.
    auto drained = co_await store.drain(old.descriptor);
    CO_ASSERT_OK(drained);
    EXPECT_EQ(drained->mode, Control::Mode::Bypass);
    EXPECT_EQ(drained->descriptor, old.descriptor);
    CO_ASSERT_OK(co_await store.retireUnconfirmed(old.descriptor));
    auto installed = co_await store.tryInstall(replacement);
    CO_ASSERT_OK(installed);
    EXPECT_FALSE(installed->has_value());
    auto record = co_await store.read(replacement.descriptor.shard);
    CO_ASSERT_OK(record);
    CO_ASSERT_TRUE(record->has_value());
    EXPECT_EQ(record->value().descriptor, replacement.descriptor);
    EXPECT_EQ(replacement.baseInstance, old.descriptor.instanceId);
  }());
}

TEST_F(TestControlStore, RecoveryTokenFenceIsIndependentOfShardFenceAndShardState) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const String prefix(kControlPrefix);
    auto store = ControlStore::forTesting(db_);
    const auto desc = fakeDescriptor();
    CO_ASSERT_OK(co_await activate(store, desc));

    kv::FDBTransaction affected{kv::fdb::Transaction(db_)};
    kv::FDBTransaction unaffected{kv::fdb::Transaction(db_)};
    // Both transactions use the same shard, but different recovery tokens.
    CO_ASSERT_OK(co_await affected.addReadConflict(ControlKeys::control(desc.shard)));
    CO_ASSERT_OK(co_await unaffected.addReadConflict(ControlKeys::control(desc.shard)));
    CO_ASSERT_OK(co_await affected.addReadConflict(ControlKeys::fence(7)));
    CO_ASSERT_OK(co_await unaffected.addReadConflict(ControlKeys::fence(8)));
    CO_ASSERT_OK(co_await affected.getReadVersion());
    CO_ASSERT_OK(co_await unaffected.getReadVersion());
    CO_ASSERT_OK(co_await affected.addWriteConflictRange(prefix + "affected", prefix + "affected0"));
    CO_ASSERT_OK(co_await unaffected.addWriteConflictRange(prefix + "unaffected", prefix + "unaffected0"));
    const std::array<uint32_t, 2> tokens{7, 7};
    auto bound = co_await store.fenceTokens(tokens);
    CO_ASSERT_OK(bound);
    EXPECT_GT(*bound, 0);
    CO_ASSERT_ERROR(co_await affected.commit(), TransactionCode::kConflict);
    CO_ASSERT_OK(co_await unaffected.commit());

    CO_ASSERT_ERROR(co_await store.fenceTokens(std::span<const uint32_t>{}), StatusCode::kInvalidArg);
    const std::array<uint32_t, 1> invalid{kFenceTokenCount};
    CO_ASSERT_ERROR(co_await store.fenceTokens(invalid), StatusCode::kInvalidArg);
    // Bounds depend on the fences only: a draining or retired shard can still
    // bound the registrations it left behind.
    CO_ASSERT_OK(co_await store.drain(desc));
    CO_ASSERT_OK(co_await store.fenceTokens(tokens));
    CO_ASSERT_OK(co_await store.deactivate(desc));
    auto retired = co_await store.fenceTokens(tokens);
    CO_ASSERT_OK(retired);
    EXPECT_GT(*retired, *bound);
  }());
}

TEST_F(TestControlStore, TokenRecoverySharesOneBarrierAndRetriesUnknownOutcome) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
    const auto desc = fakeDescriptor();
    auto active = co_await activate(store, desc);
    CO_ASSERT_OK(active);
    const std::array<uint32_t, 3> tokens{3, 4, 3};
    const auto commits = faults.commits;
    faults.loseCommitReply = true;
    CO_ASSERT_ERROR(co_await store.fenceTokens(tokens), TransactionCode::kMaybeCommitted);
    auto bound = co_await store.fenceTokens(tokens);
    CO_ASSERT_OK(bound);
    EXPECT_EQ(faults.commits, commits + 2);
    EXPECT_GT(*bound, active->floorVersion);
  }());
}

TEST_F(TestControlStore, RetireUnconfirmedFencesLateActivationAndPreservesOtherInstance) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_);
    const auto unconfirmed = fakeDescriptor();
    const auto controlKey = ControlKeys::control(unconfirmed.shard);

    // Model a previously issued activation that read absence but whose commit
    // may still be outstanding. A control read alone cannot rule it out.
    kv::FDBTransaction lateActivation{kv::fdb::Transaction(db_)};
    auto missing = co_await lateActivation.get(controlKey);
    CO_ASSERT_OK(missing);
    CO_ASSERT_FALSE(missing->has_value());
    CO_ASSERT_OK(co_await lateActivation.set(controlKey, "late-activation"));
    CO_ASSERT_OK(co_await store.retireUnconfirmed(unconfirmed));
    CO_ASSERT_ERROR(co_await lateActivation.commit(), TransactionCode::kConflict);

    const auto live = fakeDescriptor();
    CO_ASSERT_OK(co_await activate(store, live));
    CO_ASSERT_OK(co_await store.retireUnconfirmed(unconfirmed));
    auto stillLive = co_await store.read(live.shard);
    CO_ASSERT_OK(stillLive);
    CO_ASSERT_TRUE(stillLive->has_value());
    EXPECT_EQ(stillLive->value().descriptor, live);
    EXPECT_EQ(stillLive->value().mode, Control::Mode::Active);
    CO_ASSERT_OK(co_await store.retireUnconfirmed(live));
    auto retired = co_await store.read(live.shard);
    CO_ASSERT_OK(retired);
    CO_ASSERT_TRUE(retired->has_value());
    EXPECT_EQ(retired->value().mode, Control::Mode::Bypass);
  }());
}

TEST_F(TestControlStore, ActivationConfirmsUnknownCommitWithoutPublishingAgain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
    const auto descriptor = fakeDescriptor();
    CO_ASSERT_OK(co_await publishWriteOnly(store, descriptor));
    ControlStore::Activation activation(descriptor);
    const auto commits = faults.commits;
    faults.loseCommitReply = true;
    CO_ASSERT_ERROR(co_await store.tryActivate(activation), TransactionCode::kMaybeCommitted);
    auto committed = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(committed);
    EXPECT_EQ(committed->value().mode, Control::Mode::Active);
    const auto floor = committed->value().floorVersion;
    EXPECT_GT(floor, 0);
    auto confirmed = co_await store.tryActivate(activation);
    CO_ASSERT_OK(confirmed);
    CO_ASSERT_TRUE(confirmed->has_value());
    EXPECT_EQ(confirmed->value().descriptor, descriptor);
    EXPECT_EQ(confirmed->value().floorVersion, floor);
    EXPECT_EQ(faults.commits, commits + 1);
  }());
}

TEST_F(TestControlStore, RetirementRetriesUnknownBarrierBeforeCompleting) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
    const auto descriptor = fakeDescriptor();
    const auto key = ControlKeys::control(descriptor.shard);
    kv::FDBTransaction late{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await late.get(key));
    CO_ASSERT_OK(co_await late.set(key, "late-install"));
    ControlStore::Retirement retirement(descriptor);
    faults.loseCommitReply = true;
    CO_ASSERT_ERROR(co_await store.tryRetire(retirement), TransactionCode::kMaybeCommitted);
    CO_ASSERT_ERROR(co_await late.commit(), TransactionCode::kConflict);
    auto retired = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(retired);
    EXPECT_TRUE(*retired);
    EXPECT_EQ(faults.commits, 2);
  }());
}

TEST_F(TestControlStore, RetirementKeepsConfirmedBarrierAcrossUnknownDrain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
    const auto descriptor = fakeDescriptor();
    CO_ASSERT_OK(co_await activate(store, descriptor));
    const auto commits = faults.commits;
    // Arm reply loss only after the barrier has committed, at the next read
    // that starts ACTIVE -> DRAIN.
    faults.afterFenceWrite = [&]() -> CoTask<void> {
      faults.afterControlRead = [&]() -> CoTask<void> {
        faults.loseCommitReply = true;
        co_return;
      };
      co_return;
    };
    ControlStore::Retirement retirement(descriptor);
    CO_ASSERT_ERROR(co_await store.tryRetire(retirement), TransactionCode::kMaybeCommitted);
    auto draining = co_await store.read(descriptor.shard);
    CO_ASSERT_OK(draining);
    EXPECT_EQ(draining->value().mode, Control::Mode::Drain);
    auto retired = co_await store.tryRetire(retirement);
    CO_ASSERT_OK(retired);
    EXPECT_TRUE(*retired);
    // One barrier, one unknown DRAIN commit and one BYPASS commit.
    EXPECT_EQ(faults.commits, commits + 3);
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory
