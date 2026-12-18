#include <array>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <limits>
#include <thread>

#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Writer.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/WriterTestHelpers.h"

namespace hf3fs::meta_cache_directory {
using client::ControlView;
using client::Permit;
using client::Writer;
using test::commitWith;
namespace {
class ObservedTransaction : public kv::FDBTransaction {
 public:
  using FDBTransaction::FDBTransaction;
  size_t reads = 0, commits = 0;
  std::function<CoTask<void>()> beforeCommit;
  CoTryTask<std::optional<String>> get(std::string_view key) override {
    ++reads;
    co_return co_await FDBTransaction::get(key);
  }
  CoTryTask<void> commit() override {
    ++commits;
    if (beforeCommit) co_await beforeCommit();
    co_return co_await FDBTransaction::commit();
  }
};
class TestControlView : public CacheFDBTestBase {
 protected:
  String prefix() { return "unittest.permits." + Uuid::random().toHexString() + "/"; }
};

TEST_F(TestControlView, CachedBypassLateCommitConflictsWithActivationBarrier) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    test::MemoryDirectory directory;
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    CO_ASSERT_TRUE(permits.permit(0));
    EXPECT_TRUE(permits.permit(0)->bypass());
    CO_ASSERT_FALSE(co_await store.activate(directory.descriptor));  // no direct BYPASS -> ACTIVE
    ObservedTransaction txn{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await txn.set(name + "business", "late"));
    txn.beforeCommit = [&]() -> CoTask<void> {
      auto published = co_await publishWriteOnly(store, directory.descriptor);
      CO_ASSERT_OK(published);
      EXPECT_EQ(published->floorVersion, 0);
      auto began = BootClock::now();
      auto active = co_await store.activate(directory.descriptor);
      CO_ASSERT_OK(active);
      EXPECT_GE((BootClock::now() - began).count(), (200_ms).count());
      EXPECT_GT(active->floorVersion, 0);
    };
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::prefix("parent/")), inShard(Dependency::point("parent/child"))};
    auto result = co_await commitWith(writer, txn, deps);

    EXPECT_EQ(txn.reads, 0);
    EXPECT_EQ(directory.beginCalls, 0);
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
    EXPECT_EQ(result.commitStatus.code(), TransactionCode::kConflict);
    co_await writer.stop();
  }());
}

TEST_F(TestControlView, WriteOnlyAndDrainRegisterWithTheRecordedInstanceWithoutReadingControl) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    auto held = permits.permit(0);
    CO_ASSERT_TRUE(held);
    EXPECT_FALSE(held->bypass());
    EXPECT_FALSE(held->canCacheRead());
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key")), inShard(Dependency::prefix("parent"))};
    ObservedTransaction first{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await first.set(name + "first", "value"));
    auto committed = co_await commitWith(writer, first, deps);

    EXPECT_EQ(committed.outcome, CommitOutcome::Committed);
    EXPECT_EQ(first.reads, 0);
    EXPECT_GT(directory.beginCalls, 0);
    auto control = co_await store.read(0);
    CO_ASSERT_OK(control);
    EXPECT_EQ((**control).mode, Control::Mode::WriteOnly);
    EXPECT_EQ((**control).floorVersion, 0);
    CO_ASSERT_OK(co_await store.activate(directory.descriptor));
    CO_ASSERT_OK(co_await permits.refresh());
    EXPECT_TRUE(permits.permit(0)->canCacheRead());
    // DRAIN keeps issuing write permits to the old instance; only cache reads stop.
    CO_ASSERT_OK(co_await store.drain(directory.descriptor));
    CO_ASSERT_OK(co_await permits.refresh());
    auto draining = permits.permit(0);
    CO_ASSERT_TRUE(draining);
    EXPECT_FALSE(draining->bypass());
    EXPECT_FALSE(draining->canCacheRead());
    EXPECT_EQ(*draining->writeTarget(), directory.descriptor);
    ObservedTransaction second{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await second.set(name + "second", "value"));
    auto next = co_await commitWith(writer, second, deps);

    EXPECT_EQ(next.outcome, CommitOutcome::Committed);
    EXPECT_EQ(second.reads, 0);
    auto began = BootClock::now();
    CO_ASSERT_OK(co_await store.deactivate(directory.descriptor));
    EXPECT_GE((BootClock::now() - began).count(), (200_ms).count());
    EXPECT_FALSE(held->valid());
    CO_ASSERT_OK(co_await permits.refresh());
    CO_ASSERT_TRUE(permits.permit(0));
    EXPECT_TRUE(permits.permit(0)->bypass());
    co_await writer.stop();
  }());
}

TEST_F(TestControlView, ReadTargetRequiresAFreshActiveRecord) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    // WRITE_ONLY has not drained the earlier BYPASS permits: no cache reads.
    EXPECT_FALSE(view.readPermit(0));
    CO_ASSERT_OK(co_await store.activate(directory.descriptor));
    CO_ASSERT_OK(co_await view.refresh());
    auto target = view.readPermit(0);
    CO_ASSERT_TRUE(target);
    EXPECT_EQ(target->control->descriptor, directory.descriptor);
    // The descriptor is only as fresh as the snapshot that carries it.
    std::this_thread::sleep_for(std::chrono::milliseconds(110));
    EXPECT_FALSE(view.readPermit(0));
    CO_ASSERT_OK(co_await view.refresh());
    CO_ASSERT_TRUE(view.readPermit(0));
    // DRAIN stops cache reads while write permits keep being issued.
    CO_ASSERT_OK(co_await store.drain(directory.descriptor));
    CO_ASSERT_OK(co_await view.refresh());
    EXPECT_FALSE(view.readPermit(0));
    CO_ASSERT_TRUE(view.permit(0));
  }());
}

TEST_F(TestControlView, ExpirationAfterRegistrationCancelsBeforeCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    auto permit = permits.permit(0);
    CO_ASSERT_TRUE(permit);
    bool delayed = false;
    directory.afterBegin = [&] {
      if (!std::exchange(delayed, true)) {
        while (BootClock::now() <= permit->deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    };
    ObservedTransaction txn{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await txn.set(name + "business", "must not commit"));
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    auto result = co_await commitWith(writer, txn, deps);

    EXPECT_EQ(txn.commits, 0);
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
    EXPECT_EQ(result.commitStatus.code(), TransactionCode::kRetryable);
    EXPECT_EQ(directory.word(deps[0].bucket()), 0);
    co_await writer.stop();
  }());
}

class DelayedControlRead final : public kv::FDBTransaction {
 public:
  DelayedControlRead(kv::fdb::Transaction transaction, folly::coro::Baton &entered, folly::coro::Baton &proceed)
      : FDBTransaction(std::move(transaction)),
        entered_(entered),
        proceed_(proceed) {}
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    auto result = co_await FDBTransaction::snapshotGetRange(begin, end, limit);
    if (!std::exchange(delayed_, true)) {
      entered_.post();
      co_await proceed_;
    }
    co_return std::move(result);
  }

 private:
  bool delayed_ = false;
  folly::coro::Baton &entered_, &proceed_;
};
TEST_F(TestControlView, OlderRefreshCannotResurrectPermitsAfterDrain) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    bool delay = false;
    folly::coro::Baton entered, proceed;
    auto factory = [&]() -> std::unique_ptr<kv::IReadWriteTransaction> {
      kv::fdb::Transaction native(db_);
      std::unique_ptr<kv::FDBTransaction> transaction;
      if (std::exchange(delay, false))
        transaction = std::make_unique<DelayedControlRead>(std::move(native), entered, proceed);
      else
        transaction = std::make_unique<kv::FDBTransaction>(std::move(native));
      return std::unique_ptr<kv::IReadWriteTransaction>(std::move(transaction));
    };
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms, factory);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    CO_ASSERT_TRUE(permits.permit(0));
    delay = true;
    auto drain = [&]() -> CoTask<void> {
      co_await entered;
      SCOPE_EXIT { proceed.post(); };
      CO_ASSERT_OK(co_await store.drain(directory.descriptor));  // WRITE_ONLY retires to BYPASS at once
      CO_ASSERT_OK(co_await permits.refresh());
      CO_ASSERT_TRUE(permits.permit(0));
      EXPECT_TRUE(permits.permit(0)->bypass());
    };
    auto [old, ignored] = co_await folly::coro::collectAll(permits.refresh(), drain());
    CO_ASSERT_OK(old);
    // The delayed older snapshot must not reinstall the registration permit.
    CO_ASSERT_TRUE(permits.permit(0));
    EXPECT_TRUE(permits.permit(0)->bypass());
  }());
}

// Keep the reported version deterministic while the underlying transaction still
// reads real FDB data. This exercises equal-version renewal and reply ordering.
class FixedControlVersion : public kv::FDBTransaction {
 public:
  FixedControlVersion(kv::fdb::Transaction txn, int64_t version, std::function<CoTask<void>()> afterRead)
      : FDBTransaction(std::move(txn)),
        version_(version),
        afterRead_(std::move(afterRead)) {}
  CoTryTask<int64_t> getReadVersion() override {
    auto version = co_await FDBTransaction::getReadVersion();
    CO_RETURN_ON_ERROR(version);
    co_return version_;
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    auto result = co_await FDBTransaction::snapshotGetRange(begin, end, limit);
    if (auto hook = std::exchange(afterRead_, {})) co_await hook();
    co_return std::move(result);
  }

 private:
  int64_t version_;
  std::function<CoTask<void>()> afterRead_;
};

TEST_F(TestControlView, ImmutableSnapshotRenewalOrderingAndInvalidation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    int64_t version = 10;
    std::function<CoTask<void>()> afterRead;
    auto factory = [&]() -> std::unique_ptr<kv::IReadWriteTransaction> {
      return std::make_unique<FixedControlVersion>(kv::fdb::Transaction(db_), version, std::exchange(afterRead, {}));
    };
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms, factory);
    auto setup = ControlStore::forTesting(db_, 100_ms, 200_ms);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(setup, directory.descriptor));
    ControlView view(store);
    EXPECT_FALSE(view.permit(0));
    CO_ASSERT_OK(co_await view.refresh());
    auto held = view.snapshot();
    auto permit = held->permit(0);
    CO_ASSERT_TRUE(permit);
    EXPECT_EQ(permit->control.get(), held->permit(0)->control.get());
    EXPECT_EQ(permit->control.get(), view.observe(0).control.get());
    EXPECT_FALSE(held->permit(Layout::shardCount()));

    // Renew at the same FDB version; the held generation keeps its own deadline.
    co_await folly::coro::sleep(std::chrono::milliseconds(2));
    CO_ASSERT_OK(co_await view.refresh());
    auto renewed = view.snapshot();
    EXPECT_GT(renewed->permit(0)->deadline, permit->deadline);
    EXPECT_EQ(held->permit(0)->deadline, permit->deadline);

    // A late equal-version reply cannot replace the later-started refresh.
    folly::coro::Baton entered, proceed;
    afterRead = [&]() -> CoTask<void> {
      entered.post();
      co_await proceed;
    };
    std::shared_ptr<const ControlView::Snapshot> latest;
    auto newer = [&]() -> CoTask<void> {
      co_await entered;
      SCOPE_EXIT { proceed.post(); };
      co_await folly::coro::sleep(std::chrono::milliseconds(2));
      CO_ASSERT_OK(co_await view.refresh());
      latest = view.snapshot();
    };
    auto [old, ignored] = co_await folly::coro::collectAll(view.refresh(), newer());
    CO_ASSERT_OK(old);
    EXPECT_EQ(view.snapshot(), latest);

    // A lower version loses even when its request starts later.
    version = 9;
    CO_ASSERT_OK(co_await view.refresh());
    EXPECT_EQ(view.snapshot(), latest);

    // A retirement observed in a newer generation revokes the write target;
    // older replies cannot resurrect it. Other shards keep their implicit
    // BYPASS permits.
    auto retired = co_await setup.drain(directory.descriptor);
    CO_ASSERT_OK(retired);
    EXPECT_EQ(retired->mode, Control::Mode::Bypass);
    version = 11;
    CO_ASSERT_OK(co_await view.refresh());
    auto bypassed = view.snapshot();
    CO_ASSERT_TRUE(view.permit(0));
    EXPECT_TRUE(view.permit(0)->bypass());
    EXPECT_TRUE(view.observe(0).valid);
    CO_ASSERT_TRUE(view.permit(1));
    EXPECT_TRUE(view.permit(1)->bypass());
    version = 10;
    CO_ASSERT_OK(co_await view.refresh());
    EXPECT_EQ(view.snapshot(), bypassed);

    // Old handles are still readable, but pinning them never extends the TTL.
    while (BootClock::now() < permit->deadline) co_await folly::coro::sleep(std::chrono::milliseconds(1));
    EXPECT_FALSE(held->permit(0));
    EXPECT_FALSE(permit->valid());
    EXPECT_EQ(permit->control->descriptor, directory.descriptor);

    // A slow refresh may publish an observation, but never a fresh authorization.
    kv::FDBTransaction clear{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await clear.clear(ControlKeys::control(0)));
    CO_ASSERT_OK(co_await clear.commit());
    version = 12;
    afterRead = []() -> CoTask<void> { co_await folly::coro::sleep(std::chrono::milliseconds(110)); };
    CO_ASSERT_OK(co_await view.refresh());
    EXPECT_TRUE(view.observe(0).valid);
    EXPECT_FALSE(view.permit(0));
    EXPECT_FALSE(view.readPermit(0));
  }());
}

TEST_F(TestControlView, EveryThreadSeesEachPublicationAndHeldSnapshotsStayAlive) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    int64_t version = 10;
    auto factory = [&]() -> std::unique_ptr<kv::IReadWriteTransaction> {
      return std::make_unique<FixedControlVersion>(kv::fdb::Transaction(db_), version, nullptr);
    };
    auto store = ControlStore::forTesting(db_, 5_s, 10_s, factory);
    auto setup = ControlStore::forTesting(db_, 5_s, 10_s);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(setup, directory.descriptor));
    ControlView view(store);
    // A long-lived second thread keeps its own snapshot owner across calls.
    folly::ScopedEventBaseThread other;
    auto onOther = [&] {
      std::shared_ptr<const ControlView::Snapshot> result;
      other.getEventBase()->runInEventBaseThreadAndWait([&] { result = view.snapshot(); });
      return result;
    };

    const auto empty = view.snapshot();
    EXPECT_EQ(onOther(), empty);
    EXPECT_FALSE(empty->permit(0));

    CO_ASSERT_OK(co_await view.refresh());
    const auto first = view.snapshot();
    EXPECT_NE(first, empty);
    CO_ASSERT_TRUE(first->permit(0));
    EXPECT_EQ(view.snapshot(), first);  // no publication, same snapshot
    const auto heldOnOther = onOther();
    EXPECT_EQ(heldOnOther, first);

    // A later-started refresh at the same version publishes; both threads move
    // on, while handles taken before stay valid on either thread.
    co_await folly::coro::sleep(std::chrono::milliseconds(2));
    CO_ASSERT_OK(co_await view.refresh());
    const auto second = view.snapshot();
    EXPECT_NE(second, first);
    EXPECT_EQ(onOther(), second);
    CO_ASSERT_TRUE(heldOnOther->permit(0));
    EXPECT_LT(heldOnOther->permit(0)->deadline, second->permit(0)->deadline);
    EXPECT_EQ(first->permit(0)->deadline, heldOnOther->permit(0)->deadline);

    // A refresh that loses publishes nothing.
    version = 9;
    CO_ASSERT_OK(co_await view.refresh());
    EXPECT_EQ(view.snapshot(), second);
    EXPECT_EQ(onOther(), second);
  }());
}

TEST_F(TestControlView, DrainDuringActivationCannotBeOverwrittenAndConcurrentHelpersAreSafe) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 30_ms, 60_ms);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    auto stop = [&]() -> CoTask<void> {
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
      CO_ASSERT_OK(co_await store.drain(directory.descriptor));
    };
    auto [active, ignored] = co_await folly::coro::collectAll(store.activate(directory.descriptor), stop());
    EXPECT_FALSE(active);
    auto [one, two] = co_await folly::coro::collectAll(store.deactivate(directory.descriptor),
                                                       store.deactivate(directory.descriptor));
    EXPECT_TRUE(one && two);
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Bypass);
    CO_ASSERT_FALSE(co_await publishWriteOnly(store, directory.descriptor));
    test::MemoryDirectory replacement;
    CO_ASSERT_OK(co_await publishWriteOnly(store, replacement.descriptor));
    CO_ASSERT_FALSE(co_await store.drain(directory.descriptor));
    state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).descriptor, replacement.descriptor);
  }());
}

TEST_F(TestControlView, MixedShardsUseFixedIndependentAuthorizations) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 1_s, 2_s);
    test::MemoryDirectory directory(0);
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    const auto registered = inShard(Dependency::point("registered"), 0);
    const auto bypass = inShard(Dependency::prefix("bypass"), 1);
    std::array deps{registered, bypass};
    ObservedTransaction txn{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await txn.set(name + "business", "both"));
    Writer writer(directory, permits);
    auto result = co_await commitWith(writer, txn, deps);

    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
    EXPECT_EQ(txn.reads, 0);
    EXPECT_EQ(directory.beginCalls, 1);
    co_await writer.stop();
  }());
}

TEST_F(TestControlView, RegisteredLateCommitConflictsWithBypassBarrier) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    ObservedTransaction txn{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await txn.set(name + "business", "late"));
    txn.beforeCommit = [&]() -> CoTask<void> {
      CO_ASSERT_OK(co_await store.drain(directory.descriptor));
      CO_ASSERT_OK(co_await store.deactivate(directory.descriptor));
    };
    Writer writer(directory, permits);
    std::array deps{inShard(Dependency::point("key"))};
    auto result = co_await commitWith(writer, txn, deps);

    EXPECT_EQ(result.commitStatus.code(), TransactionCode::kConflict);
    EXPECT_EQ(txn.reads, 0);
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
    co_await writer.stop();
  }());
}

class LargeVersionTransaction : public ObservedTransaction {
 public:
  using ObservedTransaction::ObservedTransaction;
  CoTryTask<int64_t> getReadVersion() override {
    auto actual = co_await kv::FDBTransaction::getReadVersion();
    CO_RETURN_ON_ERROR(actual);
    co_return std::numeric_limits<int64_t>::max();
  }
};
TEST_F(TestControlView, BypassAcceptsFullNonnegativeVersionRange) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    test::MemoryDirectory directory;
    ControlView permits(store);
    CO_ASSERT_OK(co_await permits.refresh());
    Writer writer(directory, permits);
    LargeVersionTransaction txn{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await txn.set(name + "business", "native FDB"));
    std::array deps{inShard(Dependency::point("key"))};
    auto result = co_await commitWith(writer, txn, deps);

    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
    EXPECT_EQ(directory.beginCalls, 0);
    co_await writer.stop();
  }());
}

TEST_F(TestControlView, RetirementFencesAnUnconfirmedWriteOnlyTransition) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    kv::FDBTransaction late{kv::fdb::Transaction(db_)};
    auto key = ControlKeys::control(0);
    auto value = co_await late.get(key);
    CO_ASSERT_OK(value);
    CO_ASSERT_TRUE(value->has_value());
    CO_ASSERT_OK(co_await late.set(key, **value));
    CO_ASSERT_OK(co_await store.retireUnconfirmed(directory.descriptor));
    CO_ASSERT_ERROR(co_await late.commit(), TransactionCode::kConflict);
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Bypass);
  }());
}

TEST_F(TestControlView, PeriodicRefreshRunsWithoutBusinessTraffic) {
  auto store = ControlStore::forTesting(db_, 300_ms, 600_ms);
  CPUExecutorGroup executor(1, "PermitTest");
  ControlView permits(store);
  ASSERT_TRUE(permits.start(executor));
  const auto until = BootClock::now() + std::chrono::nanoseconds(2_s);
  while (!permits.permit(0) && BootClock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  auto first = permits.permit(0);
  ASSERT_TRUE(first);
  while (BootClock::now() <= first->deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  auto refreshed = permits.permit(0);
  while ((!refreshed || refreshed->deadline <= first->deadline) && BootClock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    refreshed = permits.permit(0);
  }
  ASSERT_TRUE(refreshed);
  EXPECT_GT(refreshed->deadline, first->deadline);
  folly::coro::blockingWait(permits.stop());
}
}  // namespace
}  // namespace hf3fs::meta_cache_directory
