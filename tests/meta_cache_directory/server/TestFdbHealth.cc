#include <array>
#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/BackgroundRunner.h"
#include "meta_cache_directory/client/DirectoryController.h"
#include "meta_cache_directory/server/FdbHealth.h"
#include "meta_cache_directory/server/MetaCacheDirectoryService.h"
#include "meta_cache_directory/server/ShardLifecycle.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/DirectoryTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::server {
namespace {

class ControlFaultEngine : public kv::MemKVEngine {
 public:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(ControlFaultEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}

    CoTryTask<std::optional<String>> get(std::string_view key) override {
      for (uint32_t shard = 0; shard < engine_.controlReads.size(); ++shard) {
        if (key != ControlKeys::control(shard)) continue;
        ++engine_.controlReads[shard];
        if (shard == 0 && engine_.blockFirst.load()) {
          engine_.entered.post();
          co_await engine_.release;
        }
        if (engine_.failControlReads.load() || engine_.failedShardReads[shard].load())
          co_return makeError(TransactionCode::kNetworkError);
      }
      auto value = co_await MemTransaction::get(key);
      if (key == ControlKeys::control(0) && engine_.holdReadReply.exchange(false)) {
        engine_.readReplyCaptured.post();
        co_await engine_.releaseReadReply;
      }
      co_return value;
    }

    CoTryTask<void> addWriteConflictRange(std::string_view begin, std::string_view end) override {
      if (begin.starts_with(kFencePrefix)) {
        if (engine_.blockFences.load()) {
          engine_.fenceEntered.post();
          co_await engine_.releaseFence;
        }
        if (engine_.failAllFences ||
            (engine_.failedToken < kFenceTokenCount && begin == ControlKeys::fence(engine_.failedToken)))
          co_return makeError(TransactionCode::kNetworkError);
      }
      co_return co_await MemTransaction::addWriteConflictRange(begin, end);
    }

    CoTryTask<void> commit() override {
      ++engine_.commits;
      if (engine_.slowFailedCommit.exchange(false)) {
        co_await folly::coro::sleep(std::chrono::milliseconds(20));
        co_return makeError(TransactionCode::kNetworkError);
      }
      if (engine_.failCommits.load()) co_return makeError(TransactionCode::kNetworkError);
      CO_RETURN_ON_ERROR(co_await MemTransaction::commit());
      if (engine_.loseCommitReply.exchange(false)) {
        engine_.blockFirst = true;
        co_return makeError(TransactionCode::kMaybeCommitted);
      }
      co_return Void{};
    }

   private:
    ControlFaultEngine &engine_;
  };

  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<Transaction>(*this);
  }
  std::atomic<bool> failControlReads = false, blockFirst = false, loseCommitReply = false;
  std::atomic<bool> failCommits = false, slowFailedCommit = false;
  std::atomic<size_t> commits = 0;
  std::atomic<bool> failAllFences = false, blockFences = false, holdReadReply = false;
  uint32_t failedToken = kFenceTokenCount;
  std::array<std::atomic<size_t>, 2> controlReads{};
  std::array<std::atomic<bool>, 2> failedShardReads{};
  folly::coro::Baton entered, release, fenceEntered, releaseFence, readReplyCaptured, releaseReadReply;
};

// Uses the actual service probe handler while the unused data path stays local.
class HealthDirectory : public test::ItemwiseDirectory {
 public:
  explicit HealthDirectory(std::shared_ptr<DirectoryShard> table, FdbHealth &health, Duration budget)
      : table_(std::move(table)),
        service_({{0, table_}}, [&health, budget] { return health.check(budget, 0_ns); }) {}
  CoTryTask<Void> begin(const ShardDescriptor &descriptor,
                        const AttemptId &attempt,
                        const std::vector<uint64_t> &buckets,
                        const CommitFence &fence) override {
    co_return table_->begin(descriptor.shard, descriptor.instanceId, attempt, buckets, fence);
  }
  CoTryTask<Void> finish(const ShardDescriptor &descriptor,
                         const AttemptId &attempt,
                         std::optional<uint64_t> bound) override {
    co_return table_->finish(descriptor.instanceId, descriptor.shard, attempt, bound);
  }
  CoTryTask<std::vector<uint64_t>> read(const ShardDescriptor &, std::vector<uint64_t>) override {
    co_return makeError(StatusCode::kNotImplemented);
  }
  CoTryTask<Void> probe(const ShardDescriptor &descriptor) override {
    serde::MessagePacket<> packet;
    serde::CallContext::ServiceWrapper wrapper;
    serde::CallContext context(packet, {}, wrapper);
    ProbeBatchReq request;
    request.items.push_back({descriptor.shard, descriptor.instanceId});
    auto response = co_await service_.probeBatch(context, request);
    CO_RETURN_ON_ERROR(response);
    co_return std::move(response->results.front());
  }

 private:
  std::shared_ptr<DirectoryShard> table_;
  MetaCacheDirectoryService service_;
};

class TestFdbHealth : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_control_check_interval(2_ms);
    config_.set_health_timeout(30_ms);
    config_.set_scan_interval(2_ms);
    config_.set_scan_stale_for(1_ns);
    health_.start(config_.control_check_interval());
  }
  void activate(ShardLifecycle &lifecycle) {
    const auto deadline = SteadyClock::now() + std::chrono::seconds(2);
    while (lifecycle.phase() != ShardLifecycle::Phase::Active && SteadyClock::now() < deadline) {
      ASSERT_OK(folly::coro::blockingWait(lifecycle.reconcileOnce()));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(lifecycle.phase(), ShardLifecycle::Phase::Active);
  }
  void retireForQuietPeriod() {
    ASSERT_NO_FATAL_FAILURE(activate(lifecycle_));
    const auto descriptor = lifecycle_.descriptor();
    ASSERT_OK(folly::coro::blockingWait(store_.drain(descriptor)));
    ASSERT_OK(folly::coro::blockingWait(store_.deactivate(descriptor)));
    ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
    ASSERT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
    ASSERT_EQ(retirementReports_, 1);
  }
  Result<Void> healthy() { return health_.check(config_.health_timeout(), config_.control_check_interval()); }
  void stopBackground(BackgroundRunner &runner) {
    lifecycle_.stopping();
    engine_.failCommits = false;
    engine_.failControlReads = false;
    for (auto &failed : engine_.failedShardReads) failed = false;
    engine_.blockFirst = false;
    engine_.blockFences = false;
    engine_.release.post();
    engine_.releaseFence.post();
    engine_.releaseReadReply.post();
    folly::coro::blockingWait(runner.stopAll());
  }
  template <typename Predicate>
  bool waitFor(Predicate predicate) {
    const auto deadline = SteadyClock::now() + std::chrono::seconds(2);
    while (!predicate() && SteadyClock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return bool(predicate());
  }
  ControlFaultEngine engine_;
  ControlStore store_ = ControlStore::forTesting(engine_);
  MetaCacheDirectoryConfig config_;
  FdbHealth health_;
  test::ShardMemory memory_;
  std::shared_ptr<DirectoryShard> table_ =
      std::make_shared<DirectoryShard>(std::vector{memory_.descriptor}, memory_.words());
  std::atomic<size_t> retirementReports_ = 0;
  ShardLifecycle lifecycle_{table_, 0, store_, health_, config_, [this](const auto &) { ++retirementReports_; }};
};

TEST_F(TestFdbHealth, InitialGraceStartsOnceForTheServer) {
  FdbHealth health;
  ASSERT_OK(health.check(0_ns, 0_ns));
  health.start();
  ASSERT_OK(health.check(1_s, 0_ns));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(health.check(10_ms, 0_ns));
  health.start();
  EXPECT_FALSE(health.check(10_ms, 0_ns));
  health.recordSuccess();
  ASSERT_OK(health.check(1_s, 0_ns));
}

TEST_F(TestFdbHealth, ShorterCadenceTakesEffectAfterTheNextRealObservation) {
  FdbHealth health;
  health.recordSuccess(1_s);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  // The old scheduled cadence remains valid while a hot-update wakeup waits
  // to run. Reading the new budget must not pretend FDB was just contacted.
  ASSERT_OK(health.check(10_ms, 1_ms));
  // Even a zero current cadence cannot discard the previous observation's
  // scheduling allowance; only a real success can adopt the shorter cadence.
  ASSERT_OK(health.check(10_ms, 0_ns));
  health.recordSuccess(1_ms);
  ASSERT_OK(health.check(10_ms, 1_ms));
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  EXPECT_FALSE(health.check(10_ms, 1_ms));
}

TEST_F(TestFdbHealth, CadenceUpdatesAndStartupCallsNeverRenewTheLastObservation) {
  FdbHealth health;
  health.recordSuccess(1_ms);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  for (size_t round = 0; round < 3; ++round) {
    ASSERT_OK(health.check(10_ms, 1_s));
    EXPECT_FALSE(health.check(10_ms, 1_ms));
    health.start(1_s);
    EXPECT_FALSE(health.check(10_ms, 1_ms));
  }
}

TEST_F(TestFdbHealth, StandbyContinuesObservingFdbThroughoutTheQuietPeriod) {
  config_.set_reactivation_delay(1_h);
  ASSERT_NO_FATAL_FAILURE(retireForQuietPeriod());
  const auto initialReads = engine_.controlReads[0].load();
  CPUExecutorGroup executor(1, "standby_health");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  ASSERT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.controlReads[0] >= initialReads + 3 && healthy(); }));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);

  engine_.failControlReads = true;
  ASSERT_TRUE(waitFor([&] { return !healthy(); }));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  engine_.failControlReads = false;
  ASSERT_TRUE(waitFor([&] { return healthy(); }));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  auto control = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(control);
  ASSERT_TRUE(*control);
  EXPECT_EQ((**control).mode, Control::Mode::Bypass);
  EXPECT_EQ((**control).descriptor, lifecycle_.descriptor());
  EXPECT_EQ(retirementReports_, 1);
}

TEST_F(TestFdbHealth, HotUpdatedCadenceWakesTheExistingLifecycleSleep) {
  using namespace std::literals;
  config_.set_control_check_interval(1_h);
  config_.set_reactivation_delay(1_h);
  ASSERT_NO_FATAL_FAILURE(retireForQuietPeriod());
  const auto initialReads = engine_.controlReads[0].load();
  CPUExecutorGroup executor(1, "hot_cadence");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  ASSERT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.controlReads[0] > initialReads; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const auto previousReads = engine_.controlReads[0].load();
  ASSERT_OK(config_.update("control_check_interval = '2ms'"sv, true));
  ASSERT_TRUE(waitFor([&] { return engine_.controlReads[0] >= previousReads + 2; }));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  EXPECT_TRUE(healthy());
}

TEST_F(TestFdbHealth, ShorterQuietPeriodWakesTheExistingLifecycleSleep) {
  using namespace std::literals;
  config_.set_control_check_interval(1_h);
  config_.set_reactivation_delay(1_h);
  ASSERT_NO_FATAL_FAILURE(retireForQuietPeriod());
  const auto retired = lifecycle_.descriptor();
  const auto initialReads = engine_.controlReads[0].load();
  CPUExecutorGroup executor(1, "hot_quiet_period");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  ASSERT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.controlReads[0] > initialReads; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_OK(config_.update("reactivation_delay = '0ns'"sv, true));
  ASSERT_TRUE(waitFor([&] { return lifecycle_.phase() != ShardLifecycle::Phase::Standby; }));
  // Shorten future rounds as well so this test also completes the same recovery
  // state machine, rather than calling a separate activation helper.
  ASSERT_OK(config_.update("control_check_interval = '2ms'"sv, true));
  ASSERT_TRUE(waitFor([&] { return lifecycle_.phase() == ShardLifecycle::Phase::Active; }));
  EXPECT_NE(lifecycle_.descriptor().instanceId, retired.instanceId);
  EXPECT_EQ(retirementReports_, 1);
}

TEST_F(TestFdbHealth, TransitionBackoffDoesNotPauseHealthChecksAndUsesHotUpdatedInterval) {
  using namespace std::literals;
  config_.set_control_retry_interval(1_h);
  engine_.failCommits = true;
  CPUExecutorGroup executor(1, "transition_backoff");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  ASSERT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.commits == 1; }));
  const auto reads = engine_.controlReads[0].load();
  ASSERT_OK(config_.update("control_retry_interval = '2h'"sv, true));
  ASSERT_TRUE(waitFor([&] { return engine_.controlReads[0] >= reads + 4; }));
  EXPECT_EQ(engine_.commits, 1);
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Installing);
  ASSERT_OK(healthy());

  engine_.failCommits = false;
  ASSERT_OK(config_.update("control_retry_interval = '1ns'"sv, true));
  ASSERT_TRUE(waitFor([&] { return lifecycle_.phase() == ShardLifecycle::Phase::Active; }));
  EXPECT_GE(engine_.commits, 3);  // failed install, successful install, activation
}

TEST_F(TestFdbHealth, SlowFailedTransitionStillRetriesBeforeTheNextHealthPeriod) {
  config_.set_control_check_interval(1_h);
  config_.set_control_retry_interval(5_ms);
  engine_.slowFailedCommit = true;
  CPUExecutorGroup executor(1, "slow_transition");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  ASSERT_TRUE(lifecycle_.startBackground(runner));
  // The first failed commit outlasts the retry interval. Its retry must still
  // be scheduled from completion, not lost behind the one-hour check period.
  ASSERT_TRUE(waitFor([&] { return lifecycle_.phase() == ShardLifecycle::Phase::WriteOnly; }));
  EXPECT_EQ(engine_.commits, 2);
  ASSERT_OK(healthy());
}

TEST_F(TestFdbHealth, UnconfirmedPublicationCannotReportHealthyForever) {
  config_.set_control_retry_interval(1_ms);
  engine_.loseCommitReply = true;
  CPUExecutorGroup executor(1, "unknown_publication");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  ASSERT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.entered.ready(); }));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(healthy());
  kv::MemTransaction direct(engine_.getKV());
  auto installed = folly::coro::blockingWait(direct.get(ControlKeys::control(0)));
  EXPECT_TRUE(installed && *installed);
  if (installed && *installed) EXPECT_EQ(Control::decode(0, **installed).mode, Control::Mode::WriteOnly);
  lifecycle_.stopping();
  engine_.blockFirst = false;
  engine_.release.post();
  folly::coro::blockingWait(runner.stopAll());
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Stopped);
  auto retired = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(retired);
  ASSERT_TRUE(*retired);
  EXPECT_EQ((**retired).mode, Control::Mode::Bypass);
}

TEST_F(TestFdbHealth, FailedControlReadExpiresAndSuccessfulReadRestoresHealth) {
  activate(lifecycle_);
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  engine_.failControlReads = true;
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  ASSERT_FALSE(healthy());
  engine_.failControlReads = false;
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  ASSERT_OK(healthy());
}

TEST_F(TestFdbHealth, AnyOwnershipCheckRefreshesOneHealthSnapshotForAllShards) {
  test::ShardMemory otherMemory(1);
  auto otherTable = std::make_shared<DirectoryShard>(std::vector{otherMemory.descriptor}, otherMemory.words());
  ShardLifecycle other(otherTable, 1, store_, health_, config_);
  activate(lifecycle_);
  activate(other);
  size_t healthChecks = 0;
  MetaCacheDirectoryService service({{0, table_}, {1, otherTable}}, [&] {
    ++healthChecks;
    return healthy();
  });
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext context(packet, {}, wrapper);
  ProbeBatchReq probe;
  probe.items = {{0, memory_.descriptor.instanceId},
                 {1, otherMemory.descriptor.instanceId},
                 {0, Uuid::zero()},
                 {2, Uuid::zero()}};
  auto expectProbe = [&](bool expectedHealthy) {
    const auto previousChecks = healthChecks;
    auto result = folly::coro::blockingWait(service.probeBatch(context, probe));
    ASSERT_OK(result);
    ASSERT_EQ(result->results.size(), 4);
    EXPECT_EQ(healthChecks, previousChecks + 1);  // One server snapshot per probe.
    EXPECT_EQ(bool(result->results[0]), expectedHealthy);
    EXPECT_EQ(bool(result->results[1]), expectedHealthy);
    ASSERT_ERROR(result->results[2], StatusCode::kInvalidArg);
    ASSERT_ERROR(result->results[3], RPCCode::kRequestRefused);
  };

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  expectProbe(false);
  engine_.failedShardReads[0] = true;
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  expectProbe(false);
  folly::coro::blockingWait(other.reconcileOnce());
  expectProbe(true);  // Shard 1's success makes both physical tables healthy.
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  expectProbe(true);  // Shard 0's failure cannot erase the shared success.

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  expectProbe(false);
  engine_.failedShardReads[0] = false;
  engine_.failedShardReads[1] = true;
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  folly::coro::blockingWait(other.reconcileOnce());
  expectProbe(true);  // The same rule works when shard 0 is the reachable one.
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  EXPECT_EQ(other.phase(), ShardLifecycle::Phase::Active);
}

TEST_F(TestFdbHealth, RecoverySuccessAndFailureNeverRefreshFdbHealth) {
  activate(lifecycle_);
  config_.set_scan_batch(1);
  for (bool failAll : {false, true}) {
    const AttemptId first{Uuid::random(), 1}, second{Uuid::random(), 1};
    ASSERT_OK(
        table_->begin(memory_.descriptor.shard, memory_.descriptor.instanceId, first, {1}, CommitFence::token(1)));
    ASSERT_OK(
        table_->begin(memory_.descriptor.shard, memory_.descriptor.instanceId, second, {2}, CommitFence::token(2)));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_FALSE(healthy());
    engine_.failedToken = 1;
    engine_.failAllFences = failAll;
    folly::coro::blockingWait(lifecycle_.recover());
    EXPECT_EQ(memory_.read(1), kLocked);
    EXPECT_EQ(memory_.read(2) == kLocked, failAll);
    ASSERT_FALSE(healthy());
    folly::coro::blockingWait(lifecycle_.reconcileOnce());
    ASSERT_OK(healthy());
    engine_.failedToken = kFenceTokenCount;
    engine_.failAllFences = false;
    folly::coro::blockingWait(lifecycle_.recover());
    EXPECT_NE(memory_.read(1), kLocked);
    EXPECT_NE(memory_.read(2), kLocked);
  }
}

TEST_F(TestFdbHealth, BlockedRecoveryDoesNotDelayOwnershipChecksOrHealth) {
  activate(lifecycle_);
  const AttemptId attempt{Uuid::random(), 1};
  ASSERT_OK(
      table_->begin(memory_.descriptor.shard, memory_.descriptor.instanceId, attempt, {1}, CommitFence::token(1)));
  engine_.blockFences = true;
  CPUExecutorGroup executor(1, "independent_control");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  EXPECT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.fenceEntered.ready(); }));
  const auto reads = engine_.controlReads[0].load();
  // Keep recovery held past the health budget. Only the independent ownership
  // checker can renew health; this also exercises a single shared executor.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  EXPECT_TRUE(waitFor([&] { return engine_.controlReads[0] > reads && healthy(); }));
  EXPECT_EQ(memory_.read(1), kLocked);
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  lifecycle_.stopping();
  engine_.blockFences = false;
  engine_.releaseFence.post();
  folly::coro::blockingWait(runner.stopAll());
}

TEST_F(TestFdbHealth, BlockedControlReadExpiresEvenWhileRecoveryCompletes) {
  activate(lifecycle_);
  const AttemptId attempt{Uuid::random(), 1};
  ASSERT_OK(table_->begin(memory_.descriptor.shard,
                          memory_.descriptor.instanceId,
                          attempt,
                          {1},
                          CommitFence::version(1000000)));
  engine_.blockFirst = true;
  CPUExecutorGroup executor(1, "blocked_control");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  EXPECT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.entered.ready(); }));
  EXPECT_TRUE(waitFor([&] { return memory_.read(1) == 1000000 && !healthy(); }));
  lifecycle_.stopping();
  engine_.blockFirst = false;
  engine_.release.post();
  folly::coro::blockingWait(runner.stopAll());
}

TEST_F(TestFdbHealth, StopWaitsForBothOwnershipReadAndRecovery) {
  activate(lifecycle_);
  const AttemptId attempt{Uuid::random(), 1};
  ASSERT_OK(
      table_->begin(memory_.descriptor.shard, memory_.descriptor.instanceId, attempt, {1}, CommitFence::token(1)));
  engine_.blockFirst = true;
  engine_.blockFences = true;
  CPUExecutorGroup executor(1, "join_background");
  BackgroundRunner runner(executor);
  SCOPE_EXIT { stopBackground(runner); };
  EXPECT_TRUE(lifecycle_.startBackground(runner));
  ASSERT_TRUE(waitFor([&] { return engine_.entered.ready(); }));
  ASSERT_TRUE(waitFor([&] { return engine_.fenceEntered.ready(); }));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    bool stopped = false;
    folly::coro::Baton stopping;
    auto stop = [&]() -> CoTask<void> {
      lifecycle_.stopping();
      stopping.post();
      co_await runner.stopAll();
      stopped = true;
    };
    auto release = [&]() -> CoTask<void> {
      co_await stopping;
      EXPECT_FALSE(stopped);
      engine_.blockFirst = false;
      engine_.release.post();
      co_await folly::coro::co_reschedule_on_current_executor;
      EXPECT_FALSE(stopped);
      engine_.blockFences = false;
      engine_.releaseFence.post();
    };
    co_await folly::coro::collectAll(stop(), release());
    EXPECT_TRUE(stopped);
  }()
                                         .scheduleOn(&executor.get(0)));
}

TEST_F(TestFdbHealth, ConcurrentLifecycleRoundIsRejectedWhileReadIsInFlight) {
  engine_.holdReadReply = true;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto overlap = [&]() -> CoTask<void> {
      co_await engine_.readReplyCaptured;
      auto overlapping = co_await lifecycle_.reconcileOnce();
      EXPECT_FALSE(overlapping);
      EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
      lifecycle_.stopping();
      engine_.releaseReadReply.post();
    };
    auto firstRound = [&]() -> CoTask<void> { CO_ASSERT_OK(co_await lifecycle_.reconcileOnce()); };
    co_await folly::coro::collectAll(firstRound(), overlap());
    CO_ASSERT_OK(co_await lifecycle_.reconcileOnce());
    EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Stopped);
    auto current = co_await store_.read(0);
    CO_ASSERT_OK(current);
    EXPECT_FALSE(*current);  // Stopping the first read must not publish a candidate.
  }());
}

TEST_F(TestFdbHealth, CleanupIntervalChangesDoNotAffectFdbHealthBudget) {
  activate(lifecycle_);
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  config_.set_scan_interval(1_h);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(healthy());
  config_.set_scan_interval(1_ns);
  EXPECT_FALSE(healthy());
  folly::coro::blockingWait(lifecycle_.reconcileOnce());
  ASSERT_OK(healthy());
}

TEST_F(TestFdbHealth, RegistrationCapacityDoesNotFailProbeOrPreventFinish) {
  auto limited = std::make_shared<DirectoryShard>(std::vector{memory_.descriptor}, memory_.words(), 1);
  const AttemptId first{Uuid::random(), 1}, rejected{Uuid::random(), 1};
  const auto instance = memory_.descriptor.instanceId;
  health_.recordSuccess();
  ASSERT_OK(limited->begin(0, instance, first, {1}, CommitFence::token(1)));
  ASSERT_ERROR(limited->begin(0, instance, rejected, {2}, CommitFence::token(2)), RPCCode::kRequestRefused);
  HealthDirectory directory(limited, health_, 1_s);
  ASSERT_OK(folly::coro::blockingWait(directory.probe(memory_.descriptor)));
  ASSERT_OK(folly::coro::blockingWait(directory.finish(memory_.descriptor, first, 123)));
  ASSERT_EQ(memory_.read(1), 123);
}

TEST_F(TestFdbHealth, UnhealthyProbeDoesNotRejectFinish) {
  const auto instance = memory_.descriptor.instanceId;
  const AttemptId attempt{Uuid::random(), 1};
  ASSERT_OK(table_->begin(0, instance, attempt, {1}, CommitFence::token(1)));
  health_.recordSuccess();
  HealthDirectory directory(table_, health_, 0_ns);
  ASSERT_FALSE(folly::coro::blockingWait(directory.probe(memory_.descriptor)));
  ASSERT_OK(folly::coro::blockingWait(directory.finish(memory_.descriptor, attempt, 123)));
  ASSERT_EQ(memory_.read(1), 123);
}

TEST_F(TestFdbHealth, ProbeUsesCurrentBudgetWithoutRefreshingFdbSuccess) {
  health_.recordSuccess();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  Duration budget = 10_ms;
  size_t budgetReads = 0;
  MetaCacheDirectoryService service({{0, table_}}, [&] {
    ++budgetReads;
    return health_.check(budget, 0_ns);
  });
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext context(packet, {}, wrapper);
  ProbeBatchReq probe;
  probe.items = {{0, memory_.descriptor.instanceId}, {0, memory_.descriptor.instanceId}};
  for (auto value : {10_ms, 1_s, 10_ms}) {
    budget = value;
    auto result = folly::coro::blockingWait(service.probeBatch(context, probe));
    ASSERT_OK(result);
    EXPECT_EQ(bool(result->results[0]), value == 1_s);
    EXPECT_EQ(bool(result->results[1]), value == 1_s);
  }
  EXPECT_EQ(budgetReads, 3);
}

TEST_F(TestFdbHealth, LifecycleTimingConfigurationSupportsHotUpdates) {
  using namespace std::literals;
  const MetaCacheDirectoryConfig defaults;
  EXPECT_EQ(defaults.reactivation_delay(), 5_min);
  EXPECT_EQ(defaults.health_timeout(), 30_s);
  // Names from unmerged revisions were never supported configuration keys.
  for (const auto update : {"scan_health_timeout = '1h'"sv, "fdb_health_timeout = '1h'"sv}) {
    ASSERT_ERROR(config_.update(update, false), StatusCode::kConfigRedundantKey);
    ASSERT_ERROR(config_.update(update, true), StatusCode::kConfigRedundantKey);
  }
  EXPECT_EQ(config_.health_timeout(), 30_ms);
  ASSERT_OK(config_.update("control_check_interval = '3ms'"sv, true));
  EXPECT_EQ(config_.control_check_interval(), 3_ms);
  ASSERT_OK(config_.update("health_timeout = '1s'"sv, true));
  EXPECT_EQ(config_.health_timeout(), 1_s);
  ASSERT_OK(config_.update("reactivation_delay = '5min'"sv, true));
  EXPECT_EQ(config_.reactivation_delay(), 5_min);
  EXPECT_FALSE(config_.update("health_timeout = '0ns'"sv, true));
  EXPECT_FALSE(config_.update("control_check_interval = '0ns'"sv, true));
  EXPECT_FALSE(config_.update("reactivation_delay = '-1ns'"sv, true));
}

TEST_F(TestFdbHealth, ClientCleanupBatchCanChangeWithoutChangingTheScanCadence) {
  using namespace std::literals;
  EXPECT_EQ(config_.client_cleanup_batch(), 512);
  const auto interval = config_.scan_interval();
  ASSERT_OK(config_.update("client_cleanup_batch = 128"sv, true));
  EXPECT_EQ(config_.client_cleanup_batch(), 128);
  EXPECT_EQ(config_.scan_interval(), interval);
  EXPECT_FALSE(config_.update("client_cleanup_batch = 0"sv, true));
  EXPECT_EQ(config_.client_cleanup_batch(), 128);
}

TEST_F(TestFdbHealth, StaleControlHeartbeatRetiresThroughDrainBeforeAllowingBypass) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto control = ControlStore::forTesting(engine_, 20_ms, 40_ms);
    ShardLifecycle lifecycle(table_, 0, control, health_, config_);
    while (lifecycle.phase() != ShardLifecycle::Phase::Active) {
      CO_ASSERT_OK(co_await lifecycle.reconcileOnce());
      co_await folly::coro::sleep(std::chrono::milliseconds(1));
    }
    const AttemptId abandoned{Uuid::random(), 1};
    CO_ASSERT_OK(
        table_->begin(memory_.descriptor.shard, memory_.descriptor.instanceId, abandoned, {1}, CommitFence::token(1)));
    health_.recordSuccess();
    co_await folly::coro::sleep(std::chrono::milliseconds(1));

    HealthDirectory directory(table_, health_, 1_ns);
    client::ControlView view(control);
    CO_ASSERT_OK(co_await view.refresh());
    client::DirectoryController::Config options;
    options.set_probe_interval(1_ms);
    options.set_retire_after_probe_failure(10_ms);
    client::DirectoryController controller(control, directory, view, options);
    CO_ASSERT_OK(co_await controller.pollOnce());
    auto current = co_await control.read(0);
    CO_ASSERT_OK(current);
    EXPECT_EQ((**current).mode, Control::Mode::Active);

    co_await folly::coro::sleep(std::chrono::milliseconds(15));
    CO_ASSERT_OK(co_await view.refresh());
    CO_ASSERT_OK(co_await controller.pollOnce());
    current = co_await control.read(0);
    CO_ASSERT_OK(current);
    EXPECT_EQ((**current).mode, Control::Mode::Drain);

    CO_ASSERT_OK(co_await view.refresh());
    CO_ASSERT_OK(co_await controller.pollOnce());
    // The controller has freshly confirmed DRAIN, but the safety wait has not
    // elapsed. Failed probes must never turn a local error directly into BYPASS.
    current = co_await control.read(0);
    CO_ASSERT_OK(current);
    EXPECT_EQ((**current).mode, Control::Mode::Drain);
    auto permit = view.permit(0);
    CO_ASSERT_TRUE(permit);
    EXPECT_FALSE(permit->bypass());

    co_await folly::coro::sleep(std::chrono::milliseconds(45));
    CO_ASSERT_OK(co_await controller.pollOnce());
    current = co_await control.read(0);
    CO_ASSERT_OK(current);
    EXPECT_EQ((**current).mode, Control::Mode::Bypass);
    permit = view.permit(0);
    CO_ASSERT_TRUE(permit);
    EXPECT_TRUE(permit->bypass());
    // The abandoned record was never unsafely unlocked. Bypass is authorized
    // by the control transition and its fence, independently of that stale word.
    EXPECT_EQ(memory_.read(1), kLocked);
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::server
