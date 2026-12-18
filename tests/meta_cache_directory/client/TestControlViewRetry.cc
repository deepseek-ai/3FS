#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>

#include "common/kv/mem/MemKVEngine.h"
#include "common/kv/mem/MemTransaction.h"
#include "meta_cache_directory/client/ControlView.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta_cache_directory {
namespace {

// Each armed counter fails that many of the next calls of its operation with
// `code`, across every transaction of the engine.
struct RefreshFaults {
  uint32_t code = TransactionCode::kRetryable;
  size_t readVersionFailures = 0, rangeFailures = 0;
  size_t readVersions = 0, ranges = 0, transactions = 0;
  BootTime lastReadVersion{};
};

class FaultyTransaction : public kv::MemTransaction {
 public:
  FaultyTransaction(kv::mem::MemKV &mem, RefreshFaults &faults)
      : MemTransaction(mem),
        faults_(faults) {}
  CoTryTask<int64_t> getReadVersion() override {
    ++faults_.readVersions;
    if (faults_.readVersionFailures) {
      --faults_.readVersionFailures;
      co_return makeError(faults_.code, "injected read version failure");
    }
    faults_.lastReadVersion = BootClock::now();
    co_return co_await MemTransaction::getReadVersion();
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    CO_RETURN_ON_ERROR(fail());
    co_return co_await MemTransaction::snapshotGetRange(begin, end, limit);
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    CO_RETURN_ON_ERROR(fail());
    co_return co_await MemTransaction::getRange(begin, end, limit);
  }

 private:
  Result<Void> fail() {
    ++faults_.ranges;
    if (faults_.rangeFailures) {
      --faults_.rangeFailures;
      return makeError(faults_.code, "injected range read failure");
    }
    return Void{};
  }
  RefreshFaults &faults_;
};

class FaultyEngine : public kv::IKVEngine {
 public:
  FaultyEngine(kv::mem::MemKV &mem, RefreshFaults &faults)
      : mem_(mem),
        faults_(faults) {}
  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return createReadWriteTransaction();
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    ++faults_.transactions;
    return std::make_unique<FaultyTransaction>(mem_, faults_);
  }

 private:
  kv::mem::MemKV &mem_;
  RefreshFaults &faults_;
};

class TestControlViewRetry : public ::testing::Test {
 protected:
  static constexpr Duration kTTL = 1_s;
  // Short backoffs keep the tests fast; three retries cover the first case.
  static constexpr client::ControlRefreshRetry kRetry{1_ms, 3};
  kv::MemKVEngine authoritative_;
  RefreshFaults faults_;
  FaultyEngine control_{authoritative_.getKV(), faults_};
};

TEST_F(TestControlViewRetry, RetryableErrorsAreRetriedWithinOneRefresh) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto setup = ControlStore::forTesting(authoritative_, kTTL, kTTL * 2);
    auto store = ControlStore::forTesting(control_, kTTL, kTTL * 2);
    test::MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(setup, directory.descriptor));
    client::ControlView view(store, kRetry);

    // E.g. cluster_version_changed while the FDB client connects at startup.
    faults_.readVersionFailures = 2;
    faults_.rangeFailures = 1;
    const auto started = BootClock::now();
    CO_ASSERT_OK(co_await view.refresh());

    // One fresh transaction; every retry takes a new read version.
    EXPECT_EQ(faults_.transactions, 1);
    EXPECT_EQ(faults_.readVersions, 4);
    EXPECT_EQ(faults_.ranges, 2);
    const auto permit = view.permit(0);
    CO_ASSERT_TRUE(permit);
    CO_ASSERT_FALSE(permit->bypass());
    EXPECT_EQ(permit->control->descriptor, directory.descriptor);
    // Permits are timed from the start of the refresh, not from the read
    // version that finally succeeded after the retry backoffs.
    EXPECT_GE(permit->deadline, started + std::chrono::nanoseconds(kTTL));
    EXPECT_LT(permit->deadline, faults_.lastReadVersion + std::chrono::nanoseconds(kTTL));
  }());
}

TEST_F(TestControlViewRetry, NonRetryableErrorFailsWithoutRetry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(control_, kTTL, kTTL * 2);
    client::ControlView view(store, kRetry);
    faults_.code = TransactionCode::kNetworkError;
    faults_.readVersionFailures = 1;
    CO_ASSERT_ERROR(co_await view.refresh(), TransactionCode::kNetworkError);
    EXPECT_EQ(faults_.readVersions, 1);
    EXPECT_FALSE(view.permit(0));

    faults_.rangeFailures = 1;
    CO_ASSERT_ERROR(co_await view.refresh(), TransactionCode::kNetworkError);
    EXPECT_EQ(faults_.ranges, 1);
    EXPECT_FALSE(view.permit(0));

    CO_ASSERT_OK(co_await view.refresh());
    EXPECT_TRUE(view.permit(0));
  }());
}

TEST_F(TestControlViewRetry, PersistentRetryableErrorGivesUpAfterBoundedRetries) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(control_, kTTL, kTTL * 2);
    client::ControlView view(store, kRetry);
    faults_.readVersionFailures = std::numeric_limits<size_t>::max();
    CO_ASSERT_ERROR(co_await view.refresh(), TransactionCode::kRetryable);
    EXPECT_EQ(faults_.readVersions, kRetry.maxRetries + 1);  // the first attempt and every retry
    EXPECT_EQ(faults_.transactions, 1);
    EXPECT_FALSE(view.permit(0));
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory
