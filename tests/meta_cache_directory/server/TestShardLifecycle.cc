#include <csignal>
#include <cstdio>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/kv/mem/MemKVEngine.h"
#include "meta_cache_directory/server/ShardLifecycle.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::server {
namespace {

class RetirementLogHandler : public folly::LogHandler {
 public:
  void handleMessage(const folly::LogMessage &message, const folly::LogCategory *) override {
    if (message.getLevel() != folly::LogLevel::DFATAL) return;
    messages.push_back(message.getMessage());
    // Debug DFATAL aborts immediately; make the diagnostic visible to the death
    // test even when the normal test logger writes only to per-suite files.
    if constexpr (folly::kIsDebug) std::fprintf(stderr, "%s\n", message.getMessage().c_str());
  }
  void flush() override {}
  folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig("retirement_test"); }
  std::vector<String> messages;
};

// Only the default-reporter test captures process logging. Recovery tests use
// event reporting so all state-machine assertions run under Debug and Release.
class RetirementLogCapture {
 public:
  RetirementLogCapture()
      : category_(folly::LoggerDB::get().getCategory("src.meta_cache_directory.server.ShardLifecycle.cc")),
        handlers_(category_->getHandlers()),
        level_(category_->getLevelInfo()),
        propagation_(category_->getPropagateLevelMessagesToParentRelaxed()) {
    category_->replaceHandlers({logs});
    category_->setPropagateLevelMessagesToParent(folly::LogLevel::MAX_LEVEL);
    folly::LoggerDB::get().setLevel(category_, folly::LogLevel::INFO, false);
  }
  ~RetirementLogCapture() {
    category_->replaceHandlers(std::move(handlers_));
    category_->setPropagateLevelMessagesToParent(propagation_);
    folly::LoggerDB::get().setLevel(category_, level_.first, level_.second);
  }
  std::shared_ptr<RetirementLogHandler> logs = std::make_shared<RetirementLogHandler>();

 private:
  folly::LogCategory *category_;
  std::vector<std::shared_ptr<folly::LogHandler>> handlers_;
  std::pair<folly::LogLevel, bool> level_;
  folly::LogLevel propagation_;
};

// Threadsafe death tests re-execute the fixture in another process. Fixed
// identities let the parent verify both instance IDs in the child's log.
class LifecycleMemory : public test::ShardMemory {
 public:
  LifecycleMemory() { descriptor.instanceId = Uuid::from(1, 1); }
};

class LifecycleFaultEngine : public kv::MemKVEngine {
 public:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(LifecycleFaultEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}
    CoTryTask<std::optional<String>> get(std::string_view key) override {
      if (key == ControlKeys::control(0)) {
        ++engine_.controlReads;
        if (engine_.unavailable) co_return makeError(TransactionCode::kNetworkError);
      }
      co_return co_await MemTransaction::get(key);
    }
    CoTryTask<void> commit() override {
      ++engine_.commits;
      CO_RETURN_ON_ERROR(co_await MemTransaction::commit());
      if (std::exchange(engine_.loseCommitReply, false)) co_return makeError(TransactionCode::kMaybeCommitted);
      co_return Void{};
    }

   private:
    LifecycleFaultEngine &engine_;
  };
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<Transaction>(*this);
  }
  bool unavailable = false;
  bool loseCommitReply = false;
  size_t controlReads = 0;
  size_t commits = 0;
};

class TestShardLifecycle : public ::testing::Test {
 protected:
  void SetUp() override {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ASSERT_TRUE(config_.set_control_retry_interval(1_ns));
  }
  void publishActive() {
    for (size_t round = 0; round < 8 && lifecycle_.phase() != ShardLifecycle::Phase::Active; ++round)
      ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
    ASSERT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  }
  void retireExternally(const ShardDescriptor &descriptor) {
    ASSERT_OK(folly::coro::blockingWait(store_.drain(descriptor)));
    ASSERT_OK(folly::coro::blockingWait(store_.deactivate(descriptor)));
  }
  template <typename Fn>
  void expectRetirement(Fn action, std::string_view mode, const Uuid &observed, size_t eventCount = 1) {
    const auto retired = lifecycle_.descriptor();
    const auto previous = lifecycle_.phase();
    ASSERT_NO_FATAL_FAILURE(action());
    ASSERT_EQ(events_.size(), eventCount);
    const auto &event = events_.front();
    EXPECT_EQ(event.descriptor, retired);
    EXPECT_EQ(event.phase, previous);
    EXPECT_EQ(event.observed ? magic_enum::enum_name(event.observed->mode) : std::string_view("Missing"), mode);
    EXPECT_EQ(event.observed ? event.observed->descriptor.instanceId : Uuid::zero(), observed);
  }
  void checkUntilStandby() {
    ASSERT_TRUE(config_.set_reactivation_delay(1_h));
    for (size_t round = 0; round < 3; ++round) ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
    EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  }

  LifecycleFaultEngine engine_;
  ControlStore store_ = ControlStore::forTesting(engine_);
  MetaCacheDirectoryConfig config_;
  FdbHealth health_;
  LifecycleMemory memory_;
  std::shared_ptr<DirectoryShard> table_ =
      std::make_shared<DirectoryShard>(std::vector{memory_.descriptor}, memory_.words());
  std::vector<ShardLifecycle::RetirementEvent> events_;
  ShardLifecycle lifecycle_{table_, 0, store_, health_, config_, [this](const auto &event) {
                              events_.push_back(event);
                            }};
};

TEST_F(TestShardLifecycle, DefaultReporterPreservesDfatalBehavior) {
  RetirementLogCapture capture;
  ShardLifecycle lifecycle(table_, 0, store_, health_, config_);
  for (size_t round = 0; round < 8 && lifecycle.phase() != ShardLifecycle::Phase::Active; ++round)
    ASSERT_OK(folly::coro::blockingWait(lifecycle.reconcileOnce()));
  ASSERT_EQ(lifecycle.phase(), ShardLifecycle::Phase::Active);
  const auto descriptor = lifecycle.descriptor();
  ASSERT_NO_FATAL_FAILURE(retireExternally(descriptor));
  ASSERT_TRUE(config_.set_reactivation_delay(1_h));
  const auto expected = fmt::format("shard=0 instance={} phase=Active observed_mode=Bypass observed_instance={}",
                                    descriptor.instanceId,
                                    descriptor.instanceId);
  if constexpr (folly::kIsDebug) {
    EXPECT_EXIT(
        {
          // Avoid the process-wide crash reporter obscuring the expected abort.
          std::signal(SIGABRT, SIG_DFL);
          (void)folly::coro::blockingWait(lifecycle.reconcileOnce());
        },
        ::testing::KilledBySignal(SIGABRT),
        expected);
  } else {
    for (size_t round = 0; round < 3; ++round) ASSERT_OK(folly::coro::blockingWait(lifecycle.reconcileOnce()));
    EXPECT_EQ(lifecycle.phase(), ShardLifecycle::Phase::Standby);
    ASSERT_EQ(capture.logs->messages.size(), 1);
    EXPECT_NE(capture.logs->messages.front().find("Cache directory externally retired"), String::npos);
    EXPECT_NE(capture.logs->messages.front().find(expected), String::npos);
  }
}

TEST_F(TestShardLifecycle, ExternalDrainIsReportedOnce) {
  publishActive();
  ASSERT_OK(folly::coro::blockingWait(store_.drain(memory_.descriptor)));
  expectRetirement([&] { checkUntilStandby(); }, "Drain", memory_.descriptor.instanceId);
}

TEST_F(TestShardLifecycle, ExternalBypassIsReportedOnce) {
  publishActive();
  ASSERT_OK(folly::coro::blockingWait(store_.drain(memory_.descriptor)));
  ASSERT_OK(folly::coro::blockingWait(store_.deactivate(memory_.descriptor)));
  expectRetirement([&] { checkUntilStandby(); }, "Bypass", memory_.descriptor.instanceId);
}

TEST_F(TestShardLifecycle, MissingPublishedRecordIsReportedOnce) {
  publishActive();
  auto txn = engine_.createReadWriteTransaction();
  ASSERT_OK(folly::coro::blockingWait(txn->clear(ControlKeys::control(0))));
  ASSERT_OK(folly::coro::blockingWait(txn->commit()));
  expectRetirement([&] { checkUntilStandby(); }, "Missing", Uuid::zero());
}

TEST_F(TestShardLifecycle, ReplacementIsReportedWithBothInstances) {
  publishActive();
  ASSERT_OK(folly::coro::blockingWait(store_.drain(memory_.descriptor)));
  ASSERT_OK(folly::coro::blockingWait(store_.deactivate(memory_.descriptor)));
  auto replacement = test::fakeDescriptor();
  replacement.instanceId = Uuid::from(2, 2);
  ASSERT_OK(folly::coro::blockingWait(publishWriteOnly(store_, replacement)));
  expectRetirement([&] { checkUntilStandby(); }, "WriteOnly", replacement.instanceId);
}

TEST_F(TestShardLifecycle, RetirementBeforeActivationIsReportedOnce) {
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  ASSERT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::WriteOnly);
  ASSERT_OK(folly::coro::blockingWait(store_.drain(memory_.descriptor)));
  expectRetirement([&] { checkUntilStandby(); }, "Bypass", memory_.descriptor.instanceId);
}

TEST_F(TestShardLifecycle, HealthyChecksAndPlannedShutdownDoNotReportRetirement) {
  publishActive();
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  ASSERT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  EXPECT_TRUE(events_.empty());
  lifecycle_.stopping();
  ASSERT_OK(folly::coro::blockingWait(store_.drain(memory_.descriptor)));
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Stopped);
  for (size_t round = 0; round < 3; ++round) ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Stopped);
  EXPECT_TRUE(events_.empty());
}

TEST_F(TestShardLifecycle, StartupTakesOverTheOriginalInstanceThroughTheSameLoop) {
  const auto serving = test::fakeDescriptor();
  ASSERT_OK(folly::coro::blockingWait(meta_cache_directory::activate(store_, serving)));
  ASSERT_NO_FATAL_FAILURE(publishActive());
  auto record = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(record);
  EXPECT_EQ(record->value().descriptor, lifecycle_.descriptor());
  EXPECT_NE(record->value().descriptor.instanceId, serving.instanceId);
  EXPECT_TRUE(events_.empty());
}

TEST_F(TestShardLifecycle, StartupBypassesQuietPeriodButRetirementWaits) {
  ASSERT_EQ(config_.reactivation_delay(), 5_min);
  ASSERT_NO_FATAL_FAILURE(publishActive());
  const auto initial = lifecycle_.descriptor();
  EXPECT_TRUE(events_.empty());

  ASSERT_NO_FATAL_FAILURE(retireExternally(initial));
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  ASSERT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  ASSERT_EQ(events_.size(), 1);
  const auto commits = engine_.commits;
  const auto reads = engine_.controlReads;
  for (size_t round = 0; round < 3; ++round) ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  EXPECT_EQ(engine_.commits, commits);
  EXPECT_EQ(engine_.controlReads, reads + 3);
  EXPECT_EQ(lifecycle_.descriptor(), initial);
  ASSERT_OK(config_.update(std::string_view("reactivation_delay = '2h'"), true));
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  ASSERT_OK(config_.update(std::string_view("reactivation_delay = '0ns'"), true));
  ASSERT_NO_FATAL_FAILURE(publishActive());
  EXPECT_NE(lifecycle_.descriptor().instanceId, initial.instanceId);
  EXPECT_EQ(events_.size(), 1);
}

TEST_F(TestShardLifecycle, FailedFdbReadsKeepTheCurrentIncarnation) {
  ASSERT_NO_FATAL_FAILURE(publishActive());
  const auto descriptor = lifecycle_.descriptor();
  engine_.unavailable = true;
  for (size_t round = 0; round < 3; ++round)
    ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kNetworkError);
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  EXPECT_EQ(lifecycle_.descriptor(), descriptor);
  engine_.unavailable = false;
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  EXPECT_EQ(lifecycle_.descriptor(), descriptor);
  EXPECT_TRUE(events_.empty());
}

TEST_F(TestShardLifecycle, UnknownInstallAndActivationConfirmTheOriginalIncarnation) {
  const auto descriptor = lifecycle_.descriptor();
  engine_.loseCommitReply = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kMaybeCommitted);
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Installing);
  EXPECT_EQ(lifecycle_.descriptor(), descriptor);
  auto installed = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(installed);
  EXPECT_EQ(installed->value().descriptor, descriptor);
  EXPECT_EQ(installed->value().mode, Control::Mode::WriteOnly);

  engine_.loseCommitReply = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kMaybeCommitted);
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::WriteOnly);
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Active);
  EXPECT_EQ(lifecycle_.descriptor(), descriptor);
  EXPECT_EQ(engine_.commits, 2);
  EXPECT_TRUE(events_.empty());
}

TEST_F(TestShardLifecycle, SupersededUnconfirmedCandidateWaitsForAVacantSlot) {
  const auto old = lifecycle_.descriptor();
  engine_.loseCommitReply = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kMaybeCommitted);
  ASSERT_OK(folly::coro::blockingWait(store_.drain(old)));
  const auto replacement = test::fakeDescriptor();
  ASSERT_OK(folly::coro::blockingWait(meta_cache_directory::activate(store_, replacement)));
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), StatusCode::kInvalidArg);
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
  const auto commits = engine_.commits;
  for (size_t round = 0; round < 3; ++round) ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(engine_.commits, commits);
  auto stillServing = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(stillServing);
  EXPECT_EQ(stillServing->value().descriptor, replacement);
  EXPECT_EQ(stillServing->value().mode, Control::Mode::Active);

  ASSERT_NO_FATAL_FAILURE(retireExternally(replacement));
  ASSERT_TRUE(config_.set_reactivation_delay(0_ns));
  ASSERT_NO_FATAL_FAILURE(publishActive());
  EXPECT_NE(lifecycle_.descriptor().instanceId, old.instanceId);
  EXPECT_NE(lifecycle_.descriptor().instanceId, replacement.instanceId);
  EXPECT_TRUE(events_.empty());
}

TEST_F(TestShardLifecycle, ShutdownFencesAnUnknownInstallAndNeverRearms) {
  const auto descriptor = lifecycle_.descriptor();
  engine_.loseCommitReply = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kMaybeCommitted);
  lifecycle_.stopping();
  engine_.loseCommitReply = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kMaybeCommitted);
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Drain);
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Stopped);
  auto record = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(record);
  EXPECT_EQ(record->value().mode, Control::Mode::Bypass);
  EXPECT_EQ(record->value().descriptor, descriptor);
  const auto commits = engine_.commits;
  ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
  EXPECT_EQ(engine_.commits, commits);
  EXPECT_TRUE(events_.empty());
}

TEST_F(TestShardLifecycle, FdbRecoveryReactivatesPublishedShardWithANewIdentityAndFloor) {
  ASSERT_NO_FATAL_FAILURE(publishActive());
  const auto old = lifecycle_.descriptor();
  auto before = folly::coro::blockingWait(store_.read(0));
  ASSERT_OK(before);
  const auto floor = before->value().floorVersion;
  engine_.unavailable = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kNetworkError);
  engine_.unavailable = false;
  ASSERT_NO_FATAL_FAILURE(retireExternally(old));
  engine_.unavailable = true;
  ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kNetworkError);
  engine_.unavailable = false;
  expectRetirement(
      [&] {
        ASSERT_NO_FATAL_FAILURE(checkUntilStandby());
        ASSERT_OK(config_.update(std::string_view("reactivation_delay = '0ns'"), true));
        ASSERT_NO_FATAL_FAILURE(publishActive());
        const auto next = lifecycle_.descriptor();
        EXPECT_NE(next.instanceId, old.instanceId);
        EXPECT_EQ(next.memory, old.memory);
        auto after = folly::coro::blockingWait(store_.read(0));
        ASSERT_OK(after);
        EXPECT_EQ(after->value().descriptor, next);
        EXPECT_EQ(after->value().mode, Control::Mode::Active);
        EXPECT_GT(after->value().floorVersion, floor);
        ASSERT_ERROR(table_->begin(0, old.instanceId, AttemptId{Uuid::random(), 1}, {1}, CommitFence::token(1)),
                     RPCCode::kRequestRefused);
      },
      "Bypass",
      old.instanceId);
}

TEST_F(TestShardLifecycle, RecoveryQuietPeriodDoesNotRestartOnPollingOrReadFailures) {
  ASSERT_NO_FATAL_FAILURE(publishActive());
  const auto old = lifecycle_.descriptor();
  ASSERT_NO_FATAL_FAILURE(retireExternally(old));
  expectRetirement(
      [&] {
        ASSERT_NO_FATAL_FAILURE(checkUntilStandby());
        ASSERT_OK(config_.update(std::string_view("reactivation_delay = '2h'"), true));
        ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
        EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
        engine_.unavailable = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ASSERT_ERROR(folly::coro::blockingWait(lifecycle_.reconcileOnce()), TransactionCode::kNetworkError);
        engine_.unavailable = false;
        // The elapsed offline interval already exceeds 1 ms. The successful
        // read must not start another quiet interval from this recovery time.
        ASSERT_OK(config_.update(std::string_view("reactivation_delay = '1ms'"), true));
        ASSERT_NO_FATAL_FAILURE(publishActive());
        EXPECT_NE(lifecycle_.descriptor().instanceId, old.instanceId);
      },
      "Bypass",
      old.instanceId);
}

TEST_F(TestShardLifecycle, EveryPublishedIncarnationReportsItsOwnRetirementOnce) {
  ASSERT_NO_FATAL_FAILURE(publishActive());
  const auto first = lifecycle_.descriptor();
  ASSERT_NO_FATAL_FAILURE(retireExternally(first));
  expectRetirement(
      [&] {
        ASSERT_NO_FATAL_FAILURE(checkUntilStandby());
        ASSERT_EQ(events_.size(), 1);
        ASSERT_TRUE(config_.set_reactivation_delay(0_ns));
        ASSERT_NO_FATAL_FAILURE(publishActive());
        const auto second = lifecycle_.descriptor();
        EXPECT_NE(second.instanceId, first.instanceId);
        ASSERT_NO_FATAL_FAILURE(retireExternally(second));
        ASSERT_NO_FATAL_FAILURE(checkUntilStandby());
        ASSERT_EQ(events_.size(), 2);
        EXPECT_EQ(events_.back().descriptor.instanceId, second.instanceId);
        ASSERT_TRUE(config_.set_reactivation_delay(0_ns));
        ASSERT_NO_FATAL_FAILURE(publishActive());
        EXPECT_NE(lifecycle_.descriptor().instanceId, second.instanceId);
      },
      "Bypass",
      first.instanceId,
      2);
}

TEST_F(TestShardLifecycle, PublishedShardNeverPreemptsItsServingReplacement) {
  ASSERT_NO_FATAL_FAILURE(publishActive());
  const auto old = lifecycle_.descriptor();
  ASSERT_NO_FATAL_FAILURE(retireExternally(old));
  auto replacement = test::fakeDescriptor();
  replacement.instanceId = Uuid::from(2, 2);
  ASSERT_OK(folly::coro::blockingWait(meta_cache_directory::activate(store_, replacement)));
  expectRetirement(
      [&] {
        ASSERT_NO_FATAL_FAILURE(checkUntilStandby());
        ASSERT_TRUE(config_.set_reactivation_delay(0_ns));
        const auto commits = engine_.commits;
        for (size_t round = 0; round < 4; ++round) ASSERT_OK(folly::coro::blockingWait(lifecycle_.reconcileOnce()));
        EXPECT_EQ(lifecycle_.phase(), ShardLifecycle::Phase::Standby);
        EXPECT_EQ(engine_.commits, commits);
        auto current = folly::coro::blockingWait(store_.read(0));
        ASSERT_OK(current);
        EXPECT_EQ(current->value().descriptor, replacement);
        EXPECT_EQ(current->value().mode, Control::Mode::Active);
        ASSERT_NO_FATAL_FAILURE(retireExternally(replacement));
        ASSERT_NO_FATAL_FAILURE(publishActive());
        EXPECT_NE(lifecycle_.descriptor().instanceId, old.instanceId);
      },
      "Active",
      replacement.instanceId);
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::server
