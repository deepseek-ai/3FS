#include <array>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <thread>
#include <utility>

#include "fdb/FDBTransaction.h"
#include "meta_cache_directory/client/DirectoryController.h"
#include "meta_cache_directory/client/Validator.h"
#include "meta_cache_directory/client/Writer.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta_cache_directory/common/ControlFaults.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/WriterTestHelpers.h"

namespace hf3fs::meta_cache_directory {
using client::ControlView;
using client::DirectoryController;
using client::Writer;
namespace {
class ControlledDirectory : public test::ItemwiseDirectory {
 public:
  test::AllShardsDirectory memory;
  bool healthy = true, rdmaHealthy = true;
  size_t probes = 0, readAttempts = 0;
  std::optional<status_code_t> readError;
  std::function<CoTask<void>()> duringProbe;
  CoTryTask<Void> probe(const ShardDescriptor &descriptor) override {
    ++probes;
    if (duringProbe) co_await duringProbe();
    if (!healthy) co_return makeError(RPCCode::kTimeout);
    co_return co_await memory.probe(descriptor);
  }
  CoTryTask<std::vector<uint64_t>> read(const ShardDescriptor &descriptor, std::vector<uint64_t> buckets) override {
    ++readAttempts;
    if (readError) co_return makeError(*readError);
    if (!rdmaHealthy) co_return makeError(RPCCode::kTimeout);
    co_return co_await memory.read(descriptor, std::move(buckets));
  }
  CoTryTask<Void> begin(const ShardDescriptor &descriptor,
                        const AttemptId &attempt,
                        const std::vector<uint64_t> &buckets,
                        const CommitFence &commitFence) override {
    co_return co_await memory.begin(descriptor, attempt, buckets, commitFence);
  }
  CoTryTask<Void> finish(const ShardDescriptor &descriptor,
                         const AttemptId &attempt,
                         std::optional<uint64_t> upperBound) override {
    co_return co_await memory.finish(descriptor, attempt, upperBound);
  }
};
class TestDirectoryController : public CacheFDBTestBase {
 protected:
  String prefix() { return "unittest.controller." + Uuid::random().toHexString() + "/"; }
  TestDirectoryController() {
    config_.set_poll_interval(2_ms);
    config_.set_probe_interval(5_ms);
    config_.set_retire_after_probe_failure(20_ms);
    config_.set_retry_backoff(2_ms);
  }
  // Controllers keep a reference: the fixture outlives every test body.
  const DirectoryController::Config &options() const { return config_; }
  DirectoryController::Config config_;
  // The controller observes the permits snapshot: one refresh then one round.
  static CoTryTask<void> round(ControlView &permits, DirectoryController &controller) {
    CO_RETURN_ON_ERROR(co_await permits.refresh());
    co_return co_await controller.pollOnce();
  }
  CoTask<void> finish(ControlView &permits, DirectoryController &controller, ControlStore &store) {
    for (unsigned i = 0; i < 100; ++i) {
      auto step = co_await round(permits, controller);
      if (!step) EXPECT_EQ(step.error().code(), TransactionCode::kMaybeCommitted);
      auto state = co_await store.read(0);
      CO_ASSERT_OK(state);
      if (*state && (**state).mode == Control::Mode::Bypass) co_return;
      co_await folly::coro::sleep(std::chrono::milliseconds(3));
    }
    ADD_FAILURE() << "controller did not retire shard";
  }
};

TEST_F(TestDirectoryController, SuccessfulProbeRestartsTheEntireFailureWindow) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms, faults.factory(db_));
    ControlledDirectory directory;
    auto descriptor = directory.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, descriptor));
    faults.commits = 0;
    config_.set_retire_after_probe_failure(60_ms);
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    directory.healthy = false;
    CO_ASSERT_OK(co_await round(permits, controller));
    EXPECT_EQ(directory.probes, 1);
    EXPECT_EQ(faults.commits, 0);

    co_await folly::coro::sleep(std::chrono::milliseconds(70));
    directory.healthy = true;
    CO_ASSERT_OK(co_await round(permits, controller));
    EXPECT_EQ(faults.commits, 0);
    co_await folly::coro::sleep(std::chrono::milliseconds(6));
    directory.healthy = false;
    CO_ASSERT_OK(co_await round(permits, controller));
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Active);
    EXPECT_EQ(faults.commits, 0);

    // Two failed probes are enough when they span the full window. The earlier
    // failure cannot shorten the new window after the successful probe.
    co_await folly::coro::sleep(std::chrono::milliseconds(70));
    CO_ASSERT_OK(co_await round(permits, controller));
    state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Drain);
    EXPECT_EQ(faults.commits, 1);
  }());
}

TEST_F(TestDirectoryController, IdlePersistentFailureRetiresAndRefreshesBypassPermit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms, faults.factory(db_));
    ControlledDirectory directory;
    auto descriptor = directory.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, descriptor));
    faults.commits = 0;
    directory.healthy = false;
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    co_await finish(permits, controller, store);
    EXPECT_GE(directory.probes, 2);
    EXPECT_EQ(faults.commits, 2);
    // The round that completed BYPASS refreshed the permits itself: writers see
    // the BYPASS permit without waiting for the periodic refresh.
    auto p = permits.permit(0);
    CO_ASSERT_TRUE(p);
    EXPECT_TRUE(p->bypass());
  }());
}

TEST_F(TestDirectoryController, BusinessReadErrorsDoNotTriggerFailureProbesOrRetirement) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    ControlledDirectory directory;
    auto active = co_await activate(store, directory.memory.descriptor);
    CO_ASSERT_OK(active);
    config_.set_probe_interval(1_min);
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    client::Validator validator(directory, permits);
    CO_ASSERT_OK(co_await round(permits, controller));
    CO_ASSERT_EQ(directory.probes, 1);
    const auto bucket = inShard(Dependency::point("bypass")).bucket();
    for (auto code :
         {RPCCode::kConnectRetryable, RPCCode::kRDMANoBuf, RPCCode::kTimeout, StatusCode::kDataCorruption}) {
      directory.readError = code;
      EXPECT_EQ(co_await validator.validate({{bucket, active->floorVersion}}),
                (std::vector{client::Verdict::Unavailable}));
      CO_ASSERT_OK(co_await controller.pollOnce());
      EXPECT_EQ(directory.probes, 1);
    }
    EXPECT_EQ(directory.readAttempts, 4);
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Active);
  }());
}

TEST_F(TestDirectoryController, RdmaFailureAloneDoesNotRetireWhileProbeSucceeds) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms);
    ControlledDirectory directory;
    auto active = co_await activate(store, directory.memory.descriptor);
    CO_ASSERT_OK(active);
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    client::Validator validator(directory, permits);
    const auto bucket = inShard(Dependency::point("rdma-failure")).bucket();
    directory.rdmaHealthy = false;
    for (int i = 0; i < 20; ++i) {
      CO_ASSERT_OK(co_await round(permits, controller));
      EXPECT_EQ(co_await validator.validate({{bucket, active->floorVersion}}),
                (std::vector{client::Verdict::Unavailable}));
      co_await folly::coro::sleep(std::chrono::milliseconds(6));
    }
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    CO_ASSERT_TRUE(state->has_value());
    EXPECT_EQ((**state).mode, Control::Mode::Active);
    EXPECT_GE(directory.probes, 3);
    EXPECT_EQ(directory.readAttempts, 20);
  }());
}

TEST_F(TestDirectoryController, UnknownDrainRemainsStickyAfterNetworkRecoveryAndOldObservation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms, faults.factory(db_));
    ControlledDirectory directory;
    auto descriptor = directory.memory.descriptor;
    auto active = co_await activate(store, descriptor);
    CO_ASSERT_OK(active);
    faults.commits = 0;
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    directory.healthy = false;
    faults.loseCommitReply = true;
    bool submitted = false;
    for (int i = 0; i < 30; ++i) {
      auto result = co_await round(permits, controller);
      if (!result) {
        EXPECT_EQ(result.error().code(), TransactionCode::kMaybeCommitted);
        submitted = true;
        break;
      }
      co_await folly::coro::sleep(std::chrono::milliseconds(6));
    }
    CO_ASSERT_TRUE(submitted);
    auto probesBeforeRecovery = directory.probes;
    // A stale ACTIVE read cannot prove the outstanding DRAIN never committed.
    faults.replayLastRead = true;
    directory.healthy = true;
    co_await folly::coro::sleep(std::chrono::milliseconds(5));
    CO_ASSERT_OK(co_await round(permits, controller));
    EXPECT_EQ(faults.commits, 1);
    EXPECT_EQ(directory.probes, probesBeforeRecovery);
    faults.loseCommitReply = true;
    co_await finish(permits, controller, store);
    // Unknown BYPASS is reconciled from FDB, not submitted again.
    co_await folly::coro::sleep(std::chrono::milliseconds(5));
    CO_ASSERT_OK(co_await round(permits, controller));
    EXPECT_EQ(faults.commits, 2);
    CO_ASSERT_TRUE(permits.permit(0));
    EXPECT_TRUE(permits.permit(0)->bypass());
  }());
}

TEST_F(TestDirectoryController, StaleDrainObservationAndFailedConfirmationCannotStartTheWait) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    test::ControlFaults faults;
    auto store = ControlStore::forTesting(db_, 20_ms, 40_ms, faults.factory(db_));
    ControlledDirectory directory;
    auto descriptor = directory.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, descriptor));
    CO_ASSERT_OK(co_await store.drain(descriptor));
    faults.commits = 0;
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    CO_ASSERT_OK(co_await permits.refresh());
    co_await folly::coro::sleep(std::chrono::milliseconds(50));

    // An old cached DRAIN is not the controller's own fresh confirmation.
    faults.unavailable = true;
    CO_ASSERT_ERROR(co_await controller.pollOnce(), TransactionCode::kNetworkError);
    EXPECT_EQ(faults.commits, 0);
    co_await folly::coro::sleep(std::chrono::milliseconds(50));
    faults.unavailable = false;
    CO_ASSERT_OK(co_await controller.pollOnce());
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Drain);
    EXPECT_EQ(faults.commits, 0);

    // Even after that fresh confirmation has aged out, an unavailable store
    // cannot authorize BYPASS. A later round must finish the FDB transition.
    co_await folly::coro::sleep(std::chrono::milliseconds(50));
    faults.unavailable = true;
    CO_ASSERT_ERROR(co_await controller.pollOnce(), TransactionCode::kNetworkError);
    EXPECT_EQ(faults.commits, 0);
    faults.unavailable = false;
    co_await folly::coro::sleep(std::chrono::milliseconds(5));
    co_await finish(permits, controller, store);
    EXPECT_EQ(faults.commits, 1);
    EXPECT_EQ(directory.probes, 0);
  }());
}

TEST_F(TestDirectoryController, EachHelperStartsItsOwnDrainWait) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 20_ms, 40_ms);
    ControlledDirectory directory;
    auto descriptor = directory.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, descriptor));
    CO_ASSERT_OK(co_await store.drain(descriptor));
    ControlView firstView(store), secondView(store);
    DirectoryController first(store, directory, firstView, options());
    DirectoryController second(store, directory, secondView, options());
    CO_ASSERT_OK(co_await round(firstView, first));
    co_await folly::coro::sleep(std::chrono::milliseconds(50));

    // DRAIN is old enough for the first helper, but the second helper has only
    // just confirmed it. Its first round must leave the shard in DRAIN.
    CO_ASSERT_OK(co_await round(secondView, second));
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Drain);
    CO_ASSERT_OK(co_await first.pollOnce());
    state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Bypass);
    EXPECT_EQ(directory.probes, 0);
  }());
}

TEST_F(TestDirectoryController, ReplacementCannotReuseThePreviousDrainConfirmation) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 20_ms, 40_ms);
    ControlledDirectory directory, replacement;
    const auto old = directory.memory.descriptor, next = replacement.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, old));
    CO_ASSERT_OK(co_await store.drain(old));
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    CO_ASSERT_OK(co_await round(permits, controller));

    // Another helper retires old and publishes a new ACTIVE instance. The
    // controller's elapsed deadline belongs exclusively to the old instance.
    CO_ASSERT_OK(co_await store.deactivate(old));
    CO_ASSERT_OK(co_await activate(store, next));
    CO_ASSERT_OK(co_await store.drain(next));
    CO_ASSERT_OK(co_await round(permits, controller));
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).descriptor, next);
    EXPECT_EQ((**state).mode, Control::Mode::Drain);
    co_await folly::coro::sleep(std::chrono::milliseconds(50));
    CO_ASSERT_OK(co_await round(permits, controller));
    state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).descriptor, next);
    EXPECT_EQ((**state).mode, Control::Mode::Bypass);
  }());
}

TEST_F(TestDirectoryController, ReplacingTheInstanceRestartsItsFailureWindow) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms);
    ControlledDirectory directory, replacement;
    auto old = directory.memory.descriptor, next = replacement.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, old));
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    directory.healthy = false;
    CO_ASSERT_OK(co_await round(permits, controller));
    CO_ASSERT_OK(co_await store.drain(old));
    CO_ASSERT_OK(co_await store.deactivate(old));
    CO_ASSERT_OK(co_await publishWriteOnly(store, next));

    // The old failure is already older than retire_after_probe_failure, but it says
    // nothing about the new instance, whose first probe also fails.
    CO_ASSERT_OK(co_await round(permits, controller));
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).descriptor, next);
    EXPECT_EQ((**state).mode, Control::Mode::WriteOnly);
    co_await folly::coro::sleep(std::chrono::milliseconds(25));
    CO_ASSERT_OK(co_await round(permits, controller));
    state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).descriptor, next);
    EXPECT_EQ((**state).mode, Control::Mode::Bypass);
  }());
}

TEST_F(TestDirectoryController, ExhaustedClientIdentitiesDoNotForceRetirement) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto name = prefix();
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms);
    test::MemoryDirectory directory(0, 1);
    CO_ASSERT_OK(co_await activate(store, directory.descriptor));
    const AttemptId retiredClient{Uuid::random(), 1};
    std::array deps{inShard(Dependency::point("key"))};
    const auto bucket = deps[0].bucket();
    CO_ASSERT_OK(co_await directory.begin(directory.descriptor, retiredClient, {bucket}, CommitFence::token(0)));
    CO_ASSERT_OK(co_await directory.finish(directory.descriptor, retiredClient, std::nullopt));
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    Writer writer(directory, permits);
    for (int i = 0; i < 3; ++i) {
      CO_ASSERT_OK(co_await round(permits, controller));
      kv::FDBTransaction blocked{kv::fdb::Transaction(db_)};
      CO_ASSERT_OK(co_await blocked.set(name + "business", "no"));
      auto rejected = co_await test::commitWith(writer, blocked, deps);
      EXPECT_EQ(rejected.commitStatus.code(), StatusCode::kTooManyTokens);
      EXPECT_EQ(rejected.outcome, CommitOutcome::NoEffect);
      CO_ASSERT_OK(co_await controller.pollOnce());
      co_await folly::coro::sleep(std::chrono::milliseconds(25));
    }
    CO_ASSERT_OK(co_await controller.pollOnce());
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).mode, Control::Mode::Active);

    co_await writer.stop();
  }());
}

TEST_F(TestDirectoryController, LateFailedProbeCannotRetireReplacement) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 10_ms, 20_ms);
    ControlledDirectory directory, replacement;
    auto old = directory.memory.descriptor, next = replacement.memory.descriptor;
    CO_ASSERT_OK(co_await activate(store, old));
    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    directory.healthy = false;
    CO_ASSERT_OK(co_await round(permits, controller));
    co_await folly::coro::sleep(std::chrono::milliseconds(25));
    bool changed = false;
    directory.duringProbe = [&]() -> CoTask<void> {
      if (std::exchange(changed, true)) co_return;
      CO_ASSERT_OK(co_await store.drain(old));
      CO_ASSERT_OK(co_await store.deactivate(old));
      CO_ASSERT_OK(co_await publishWriteOnly(store, next));
    };
    // This failed probe belongs to old even though its result arrives after
    // replacement. The conditional control transition must reject it.
    CO_ASSERT_ERROR(co_await round(permits, controller), StatusCode::kInvalidArg);
    CO_ASSERT_OK(co_await round(permits, controller));
    auto state = co_await store.read(0);
    CO_ASSERT_OK(state);
    EXPECT_EQ((**state).descriptor, next);
    EXPECT_EQ((**state).mode, Control::Mode::WriteOnly);
  }());
}

TEST_F(TestDirectoryController, DrainWaitsOverlapAndDoNotStopProbes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 100_ms, 200_ms);
    ControlledDirectory directory;
    constexpr uint32_t draining = 9;
    std::vector<CoTryTask<Control>> activations;
    for (uint32_t shard = 0; shard < draining; ++shard) {
      CO_ASSERT_OK(co_await publishWriteOnly(store, directory.memory.descriptorOf(shard)));
      activations.push_back(store.activate(directory.memory.descriptorOf(shard)));
    }
    auto activated = co_await folly::coro::collectAllRange(std::move(activations));
    for (const auto &result : activated) CO_ASSERT_OK(result);
    for (uint32_t shard = 0; shard < draining; ++shard)
      CO_ASSERT_OK(co_await store.drain(directory.memory.descriptorOf(shard)));
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.memory.descriptorOf(draining)));

    ControlView permits(store);
    DirectoryController controller(store, directory, permits, options());
    CO_ASSERT_OK(co_await round(permits, controller));
    for (uint32_t shard = 0; shard < draining; ++shard) {
      auto state = co_await store.read(shard);
      CO_ASSERT_OK(state);
      EXPECT_EQ((**state).mode, Control::Mode::Drain);
    }
    CO_ASSERT_EQ(directory.probes, 1);
    co_await folly::coro::sleep(std::chrono::milliseconds(6));
    CO_ASSERT_OK(co_await controller.pollOnce());
    EXPECT_EQ(directory.probes, 2);

    // All nine confirmations started in the first round. One shared wait is
    // enough; no shard waits for another shard's safety interval to finish.
    co_await folly::coro::sleep(std::chrono::milliseconds(210));
    CO_ASSERT_OK(co_await round(permits, controller));
    for (uint32_t shard = 0; shard < draining; ++shard) {
      auto state = co_await store.read(shard);
      CO_ASSERT_OK(state);
      EXPECT_EQ((**state).mode, Control::Mode::Bypass);
      auto permit = permits.permit(shard);
      CO_ASSERT_TRUE(permit);
      EXPECT_TRUE(permit->bypass());
    }
  }());
}

TEST_F(TestDirectoryController, BackgroundRoundRetiresIdleDrain) {
  auto store = ControlStore::forTesting(db_, 10_ms, 20_ms);
  ControlledDirectory directory;
  auto descriptor = directory.memory.descriptor;
  ASSERT_OK(folly::coro::blockingWait(activate(store, descriptor)));
  ASSERT_OK(folly::coro::blockingWait(store.drain(descriptor)));
  CPUExecutorGroup executor(2, "ControllerTest");
  ControlView permits(store);
  ASSERT_TRUE(permits.start(executor));
  DirectoryController controller(store, directory, permits, options());
  ASSERT_TRUE(controller.start(executor));
  bool bypass = false;
  for (int i = 0; i < 200; ++i) {
    auto state = folly::coro::blockingWait(store.read(0));
    ASSERT_OK(state);
    if (*state && (**state).mode == Control::Mode::Bypass) {
      bypass = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(bypass);
  folly::coro::blockingWait(controller.stop());
  folly::coro::blockingWait(permits.stop());
}
}  // namespace
}  // namespace hf3fs::meta_cache_directory
