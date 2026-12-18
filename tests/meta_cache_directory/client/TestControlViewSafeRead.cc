#include <array>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKVEngine.h"
#include "common/kv/mem/MemTransaction.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Validator.h"
#include "meta_cache_directory/client/Writer.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/WriterTestHelpers.h"

namespace hf3fs::meta_cache_directory {
namespace {

// Both handles share MemKV's real version history. The business handle models
// a DB-level risky default stuck at an old version; the separate control handle
// reads the current version, or fails to obtain it, for every transaction.
class SnapshotReadTransaction : public kv::MemTransaction {
 public:
  SnapshotReadTransaction(kv::mem::MemKV &mem, int64_t version, bool unavailable)
      : MemTransaction(mem),
        unavailable_(unavailable) {
    setReadVersion(version);
  }
  CoTryTask<int64_t> getReadVersion() override {
    if (unavailable_) co_return makeError(TransactionCode::kNetworkError, "control DB unavailable");
    co_return co_await MemTransaction::getReadVersion();
  }

 private:
  const bool unavailable_;
};

struct ReadFaults {
  int64_t businessVersion = 0;
  bool controlUnavailable = false;
  size_t controlRequests = 0, businessRequests = 0;
};

class SnapshotReadEngine : public kv::IKVEngine {
 public:
  SnapshotReadEngine(kv::mem::MemKV &mem, ReadFaults &faults, bool control)
      : mem_(mem),
        faults_(faults),
        control_(control) {}
  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return createReadWriteTransaction();
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    if (control_)
      ++faults_.controlRequests;
    else
      ++faults_.businessRequests;
    return std::make_unique<SnapshotReadTransaction>(mem_,
                                                     control_ ? mem_.version() : faults_.businessVersion,
                                                     control_ && faults_.controlUnavailable);
  }

 private:
  kv::mem::MemKV &mem_;
  ReadFaults &faults_;
  const bool control_;
};

class TestControlViewSafeRead : public ::testing::Test {
 protected:
  static constexpr Duration kTTL = 100_ms;
  kv::MemKVEngine authoritative_;
  ReadFaults faults_;
  SnapshotReadEngine business_{authoritative_.getKV(), faults_, false};
  SnapshotReadEngine control_{authoritative_.getKV(), faults_, true};
};

TEST_F(TestControlViewSafeRead, OldBypassCannotBeRenewedAfterActivation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto setup = ControlStore::forTesting(authoritative_, kTTL, kTTL * 2);
    auto store = ControlStore::forTesting(control_, kTTL, kTTL * 2);
    test::MemoryDirectory directory;
    client::ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    const auto old = view.permit(0);
    CO_ASSERT_TRUE(old);
    CO_ASSERT_TRUE(old->bypass());
    const auto active = co_await activate(setup, directory.descriptor);
    CO_ASSERT_OK(active);
    CO_ASSERT_FALSE(old->valid());  // Activation waited out the old BYPASS permit.

    // The independent business handle still returns the historical
    // version and missing control record, even after activation completed.
    auto ordinary = business_.createReadWriteTransaction();
    const auto ordinaryVersion = co_await ordinary->getReadVersion();
    CO_ASSERT_OK(ordinaryVersion);
    EXPECT_EQ(*ordinaryVersion, faults_.businessVersion);
    auto absent = co_await ordinary->snapshotGet(ControlKeys::control(0));
    CO_ASSERT_OK(absent);
    CO_ASSERT_FALSE(absent->has_value());

    CO_ASSERT_OK(co_await view.refresh());
    const auto current = view.permit(0);
    CO_ASSERT_TRUE(current);
    CO_ASSERT_FALSE(current->bypass());
    CO_ASSERT_TRUE(current->canCacheRead());
    EXPECT_EQ(current->control->descriptor, directory.descriptor);
    EXPECT_EQ(current->control->floorVersion, active->floorVersion);

    // A current business transaction would commit without registration if the
    // refresh incorrectly reissued the old BYPASS authorization.
    client::Writer writer(directory, view);
    SCOPE_EXIT { folly::coro::blockingWait(writer.stop()); };
    const std::array dependencies{inShard(Dependency::point("safe-read/business"))};
    kv::MemTransaction business(authoritative_.getKV());
    CO_ASSERT_OK(co_await business.set(dependencies.front().key, "value"));
    const auto committed = co_await test::commitWith(writer, business, dependencies);
    EXPECT_EQ(committed.outcome, CommitOutcome::Committed);
    EXPECT_EQ(directory.beginCalls, 1);

    EXPECT_GT(faults_.controlRequests, 0);
    EXPECT_GT(faults_.businessRequests, 0);
  }());
}

TEST_F(TestControlViewSafeRead, ReplacementFloorRejectsOldCacheWithoutReadingRetiredTable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto setup = ControlStore::forTesting(authoritative_, kTTL, kTTL * 2);
    auto store = ControlStore::forTesting(control_, kTTL, kTTL * 2);
    test::MemoryDirectory oldDirectory, replacement;
    const auto first = co_await activate(setup, oldDirectory.descriptor);
    CO_ASSERT_OK(first);
    faults_.businessVersion = authoritative_.getKV().version();
    client::ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    const auto old = view.readPermit(0);
    CO_ASSERT_TRUE(old);

    CO_ASSERT_OK(co_await setup.drain(oldDirectory.descriptor));
    CO_ASSERT_OK(co_await setup.deactivate(oldDirectory.descriptor));
    const auto next = co_await activate(setup, replacement.descriptor);
    CO_ASSERT_OK(next);
    CO_ASSERT_GT(next->floorVersion, first->floorVersion);
    CO_ASSERT_FALSE(old->valid());

    auto ordinary = business_.createReadWriteTransaction();
    const auto oldVersion = co_await ordinary->getReadVersion();
    CO_ASSERT_OK(oldVersion);
    EXPECT_EQ(*oldVersion, faults_.businessVersion);
    const auto historical = co_await setup.read(*ordinary, 0);
    CO_ASSERT_OK(historical);
    CO_ASSERT_TRUE(historical->has_value());
    EXPECT_EQ((**historical).mode, Control::Mode::Active);
    EXPECT_EQ((**historical).descriptor, oldDirectory.descriptor);

    // Every ControlStore transaction must use the same safe handle;
    // routing only ControlView refreshes there is insufficient.
    const auto confirmed = co_await store.read(0);
    CO_ASSERT_OK(confirmed);
    CO_ASSERT_TRUE(confirmed->has_value());
    EXPECT_EQ((**confirmed).descriptor, replacement.descriptor);

    CO_ASSERT_OK(co_await view.refresh());
    const auto current = view.readPermit(0);
    CO_ASSERT_TRUE(current);
    EXPECT_EQ(current->control->descriptor, replacement.descriptor);
    EXPECT_EQ(current->control->floorVersion, next->floorVersion);

    // The retired process's old table remains readable and contains zero, so
    // a renewed old ACTIVE permit would incorrectly validate this cache entry.
    // The new floor must reject it before any access to that table.
    const auto bucket = inShard(Dependency::point("safe-read/cached")).bucket();
    EXPECT_EQ(oldDirectory.word(bucket), 0);
    client::Validator validator(oldDirectory, view);
    const auto verdicts = co_await validator.validate({{bucket, first->floorVersion}});
    EXPECT_EQ(verdicts, (std::vector{client::Verdict::Stale}));
    EXPECT_EQ(oldDirectory.reads.load(), 0);
  }());
}

TEST_F(TestControlViewSafeRead, UnavailableControlDatabaseDoesNotRenewExpiredPermits) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto setup = ControlStore::forTesting(authoritative_, kTTL, kTTL * 2);
    auto store = ControlStore::forTesting(control_, kTTL, kTTL * 2);
    test::MemoryDirectory directory;
    client::ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    const auto oldSnapshot = view.snapshot();
    const auto old = oldSnapshot->permit(0);
    CO_ASSERT_TRUE(old);
    CO_ASSERT_TRUE(old->bypass());
    CO_ASSERT_OK(co_await activate(setup, directory.descriptor));
    CO_ASSERT_FALSE(old->valid());

    faults_.controlUnavailable = true;
    auto ordinary = business_.createReadWriteTransaction();
    const auto stillAvailable = co_await ordinary->getReadVersion();
    CO_ASSERT_OK(stillAvailable);
    EXPECT_EQ(*stillAvailable, faults_.businessVersion);
    CO_ASSERT_ERROR(co_await view.refresh(), TransactionCode::kNetworkError);
    EXPECT_EQ(view.snapshot(), oldSnapshot);
    EXPECT_FALSE(view.permit(0));
    EXPECT_FALSE(view.readPermit(0));

    faults_.controlUnavailable = false;
    CO_ASSERT_OK(co_await view.refresh());
    const auto recovered = view.readPermit(0);
    CO_ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->control->descriptor, directory.descriptor);
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory
