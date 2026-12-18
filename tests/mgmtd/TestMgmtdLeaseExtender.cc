#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>

#include "MgmtdTestHelper.h"
#include "common/kv/mem/MemKVEngine.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {
/// MemKVEngine that counts transaction creations.
class CountingKVEngine : public kv::IKVEngine {
 public:
  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return createReadWriteTransaction();
  }

  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    ++txnCount;
    return engine_.createReadWriteTransaction();
  }

  std::atomic<int> txnCount{0};

 private:
  kv::MemKVEngine engine_;
};
class MgmtdLeaseExtenderTest : public ::testing::Test {
 protected:
  static constexpr auto kClusterId = "clusterId";

  MgmtdLeaseExtenderTest() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(10000);
    info.clusterId = kClusterId;
    info.hostname = "hostname0";
    info.pid = 100;

    flat::ServiceGroupInfo sgi0;
    sgi0.services.insert("MgmtdService");
    sgi0.endpoints.push_back(net::Address::fromString("127.0.0.1:9999"));
    info.serviceGroups.push_back(std::move(sgi0));

    defaultConfig_.set_lease_length(60_s);
    defaultConfig_.set_extend_lease_interval(0_s);
    defaultConfig_.set_suspicious_lease_interval(10_s);

    env_ = std::make_shared<core::ServerEnv>();
    env_->setAppInfo(info);
    env_->setKvEngine(std::make_shared<kv::MemKVEngine>());
    env_->setUtcTimeGenerator(generator_);
    env_->setBackgroundExecutor(&executor_);
  }

  UtcTime now_ = UtcTime::fromMicroseconds(10000);
  std::function<UtcTime()> generator_ = [this] { return now_; };
  MgmtdConfig defaultConfig_;
  std::shared_ptr<core::ServerEnv> env_;
  CPUExecutorGroup executor_{4, "TEST"};
};

// The lease must be published without taking the global writer lock, so a long
// maintenance scan holding it cannot delay the publish and falsely demote the
// primary. With a locked publish this test deadlocks.
TEST_F(MgmtdLeaseExtenderTest, testLeasePublishDoesNotWaitOnWriterLock) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();

    // First extend acquires the lease and bootstraps (this one needs the lock).
    co_await helper.extendLease();
    auto lease0 = co_await state.currentLease(now_);
    CO_ASSERT_TRUE(lease0.has_value());
    CO_ASSERT_EQ(lease0->primary.nodeId, flat::NodeId(10000));

    // Hold the writer lock across a routine extension: it must still complete
    // and the extended lease must be visible to lock-free readers.
    {
      auto writerLock = co_await state.coScopedLock<"test">();
      now_ = now_ + 5_s;
      co_await helper.extendLease();
      auto lease1 = co_await state.currentLease(now_);
      CO_ASSERT_TRUE(lease1.has_value());
      CO_ASSERT_EQ(lease1->leaseStart, lease0->leaseStart);
      CO_ASSERT_EQ(lease1->leaseEnd, lease0->leaseEnd + 5_s);
    }
  }());
}

// A new-lease bootstrap must serialize with other writers (see the comment in
// MgmtdLeaseExtender.cc): it must not even start the FDB state load while a
// writer holds the lock; only the lease itself is published lock-free.
TEST_F(MgmtdLeaseExtenderTest, testBootstrapSerializesWithWriters) {
  auto engine = std::make_shared<CountingKVEngine>();
  env_->setKvEngine(engine);
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();

    auto writerLock = std::make_optional(co_await state.coScopedLock<"test">());

    auto extendTask = [&]() -> CoTask<void> { co_await helper.extendLease(); };
    auto checkTask = [&]() -> CoTask<void> {
      co_await folly::coro::sleep(std::chrono::milliseconds(300));
      // The lease-extend transaction committed and the lease is published
      // (bootstrapping), but the state-load transaction must not have started
      // while the writer lock is held.
      auto txnCount = engine->txnCount.load();
      auto lease = co_await state.currentLease(now_);
      writerLock.reset();  // let the bootstrap finish (before any assert, to not deadlock on failure)
      CO_ASSERT_EQ(txnCount, 1);
      CO_ASSERT_FALSE(lease.has_value());
    };
    co_await folly::coro::collectAll(extendTask(), checkTask());

    auto lease = co_await state.currentLease(now_);
    CO_ASSERT_TRUE(lease.has_value());
    CO_ASSERT_EQ(lease->primary.nodeId, flat::NodeId(10000));
  }());
}
}  // namespace
}  // namespace hf3fs::mgmtd::testing
