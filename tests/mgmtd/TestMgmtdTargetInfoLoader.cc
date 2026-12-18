#include <folly/experimental/coro/BlockingWait.h>

#include "MgmtdTestHelper.h"
#include "common/kv/KeyPrefix.h"
#include "common/kv/mem/MemKVEngine.h"
#include "mgmtd/background/MgmtdTargetInfoLoader.h"
#include "mgmtd/background/MgmtdTargetInfoPersister.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {

class LoaderKVEngine : public kv::MemKVEngine {
 public:
  std::function<CoTryTask<void>(size_t)> afterTargetRead;
  size_t targetReads = 0;

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return std::make_unique<Transaction>(*this);
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(LoaderKVEngine &engine)
        : kv::MemTransaction(engine.getKV()),
          engine_(engine) {}

    CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                               const KeySelector &end,
                                               int32_t limit) override {
      if (!begin.key.starts_with(kv::toStr(kv::KeyPrefix::TargetInfo))) {
        co_return co_await kv::MemTransaction::snapshotGetRange(begin, end, limit);
      }
      // Return one target per page, and interrupt after capturing the page to
      // exercise the loader's lease validation before applying the result.
      auto result = co_await kv::MemTransaction::snapshotGetRange(begin, end, 1);
      CO_RETURN_ON_ERROR(result);
      ++engine_.targetReads;
      if (engine_.afterTargetRead) {
        CO_RETURN_ON_ERROR(co_await engine_.afterTargetRead(engine_.targetReads));
      }
      co_return std::move(result);
    }

   private:
    LoaderKVEngine &engine_;
  };
};

class MgmtdTargetInfoLoaderTest : public ::testing::Test {
 protected:
  MgmtdTargetInfoLoaderTest() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(10000);
    info.clusterId = "clusterId";
    info.hostname = "hostname0";
    info.pid = 100;
    env_->setAppInfo(info);
    env_->setKvEngine(engine_);
    env_->setUtcTimeGenerator([this] { return now_; });
    env_->setBackgroundExecutor(&executor_);
    config_.set_lease_length(1_ms);
    config_.set_extend_lease_interval(0_s);
    config_.set_suspicious_lease_interval(100_us);
  }

  CoTryTask<void> initialize(MgmtdOperator &mgmtd) {
    MgmtdTestHelper helper(mgmtd);
    CO_RETURN_ON_ERROR(co_await helper.setRoutingInfo([](flat::RoutingInfo &ri) {
      for (uint32_t i = 1; i <= 3; ++i) {
        flat::ChainInfo chain;
        chain.chainId = flat::ChainId(i);
        chain.chainVersion = flat::ChainVersion(1);
        flat::ChainTargetInfo cti;
        cti.targetId = flat::TargetId(i);
        cti.publicState = flat::PublicTargetState::SERVING;
        chain.targets.push_back(cti);
        ri.chains[chain.chainId] = chain;

        flat::TargetInfo ti;
        ti.targetId = cti.targetId;
        ti.chainId = chain.chainId;
        ti.publicState = cti.publicState;
        ti.localState = flat::LocalTargetState::OFFLINE;
        ri.targets[ti.targetId] = ti;
      }
    }));
    auto txn = engine_->createReadWriteTransaction();
    for (uint32_t i = 1; i <= 2; ++i) {
      auto ti = target(helper.getState(), i).base();
      ti.nodeId = flat::NodeId(1);
      ti.diskIndex = i;
      CO_RETURN_ON_ERROR(co_await helper.getStore().storeTargetInfo(*txn, ti));
    }
    co_return co_await txn->commit();
  }

  TargetInfo target(MgmtdState &state, uint32_t id) {
    return *state.loadData()->routingInfo.getTargets().find(flat::TargetId(id));
  }

  void expectLoaded(MgmtdState &state) {
    for (uint32_t i = 1; i <= 3; ++i) {
      EXPECT_TRUE(target(state, i).locationInitLoaded) << i;
    }
    for (uint32_t i = 1; i <= 2; ++i) {
      const auto ti = target(state, i);
      EXPECT_EQ(ti.base().nodeId, flat::NodeId(1));
      EXPECT_EQ(ti.base().diskIndex, i);
      EXPECT_EQ(ti.persistedNodeId, ti.base().nodeId);
      EXPECT_EQ(ti.persistedDiskIndex, ti.base().diskIndex);
    }
  }

  CoTask<void> retryAfterUntrustedLease(size_t interruptedRead) {
    MgmtdOperator mgmtd(env_, config_);
    CO_AWAIT_ASSERT_OK(initialize(mgmtd));
    auto &state = MgmtdTestHelper(mgmtd).getState();
    MgmtdTargetInfoLoader loader(state);
    const auto lease = *state.loadLease();
    const auto generation = state.loadData()->leaseStartTs;
    engine_->afterTargetRead = [&](size_t read) -> CoTryTask<void> {
      if (read == interruptedRead) {
        auto untrusted = lease;
        untrusted.lease->leaseEnd = now_ + config_.suspicious_lease_interval().asUs();
        state.storeLease(std::move(untrusted));
      }
      co_return Void{};
    };

    co_await loader.run();
    CO_ASSERT_EQ(engine_->targetReads, interruptedRead);
    CO_ASSERT_TRUE(target(state, 1).locationInitLoaded);
    CO_ASSERT_EQ(target(state, 2).locationInitLoaded, interruptedRead == 3);
    CO_ASSERT_FALSE(target(state, 3).locationInitLoaded);

    engine_->afterTargetRead = {};
    state.storeLease(lease);
    CO_ASSERT_EQ(state.loadData()->leaseStartTs, generation);
    CO_AWAIT_ASSERT_OK(
        mgmtd.disableTarget(DisableTargetReq::create(String("clusterId"), flat::UserInfo{}, flat::TargetId(3), now_),
                            {}));
    co_await MgmtdTargetInfoPersister(state).run();
    CO_ASSERT_NE(target(state, 3).base().disabledPersistTimestamp, now_);

    co_await loader.run();
    expectLoaded(state);
    CO_ASSERT_EQ(engine_->targetReads, interruptedRead + 3);
    co_await MgmtdTargetInfoPersister(state).run();
    CO_ASSERT_EQ(target(state, 3).base().disabledPersistTimestamp, now_);
    auto txn = engine_->createReadWriteTransaction();
    auto stored = co_await state.store_.loadTargetInfo(*txn, flat::TargetId(3));
    CO_ASSERT_OK(stored);
    CO_ASSERT_TRUE(stored->has_value());
    CO_ASSERT_TRUE((*stored)->disabled);
    CO_ASSERT_EQ((*stored)->disabledTimestamp, now_);
  }

  UtcTime now_ = UtcTime::fromMicroseconds(10000);
  MgmtdConfig config_;
  CPUExecutorGroup executor_{4, "TEST"};
  std::shared_ptr<LoaderKVEngine> engine_ = std::make_shared<LoaderKVEngine>();
  std::shared_ptr<core::ServerEnv> env_ = std::make_shared<core::ServerEnv>();
};

TEST_F(MgmtdTargetInfoLoaderTest, CompletesOncePerLease) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, config_);
    CO_AWAIT_ASSERT_OK(initialize(mgmtd));
    auto &state = MgmtdTestHelper(mgmtd).getState();
    MgmtdTargetInfoLoader loader(state);
    co_await loader.run();
    expectLoaded(state);
    CO_ASSERT_EQ(engine_->targetReads, 3);
    co_await loader.run();
    CO_ASSERT_EQ(engine_->targetReads, 3);
  }());
}

TEST_F(MgmtdTargetInfoLoaderTest, RetriesAfterLeaseLossBetweenPages) {
  folly::coro::blockingWait(retryAfterUntrustedLease(2));
}

TEST_F(MgmtdTargetInfoLoaderTest, RetriesAfterLeaseLossBeforeFinalization) {
  folly::coro::blockingWait(retryAfterUntrustedLease(3));
}

TEST_F(MgmtdTargetInfoLoaderTest, RetriesAfterReadFailure) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, config_);
    CO_AWAIT_ASSERT_OK(initialize(mgmtd));
    auto &state = MgmtdTestHelper(mgmtd).getState();
    MgmtdTargetInfoLoader loader(state);
    engine_->afterTargetRead = [](size_t read) -> CoTryTask<void> {
      if (read == 2) co_return makeError(StatusCode::kIOError, "injected target read failure");
      co_return Void{};
    };
    co_await loader.run();
    CO_ASSERT_EQ(engine_->targetReads, 2);
    CO_ASSERT_TRUE(target(state, 1).locationInitLoaded);
    CO_ASSERT_FALSE(target(state, 2).locationInitLoaded);
    CO_ASSERT_FALSE(target(state, 3).locationInitLoaded);
    engine_->afterTargetRead = {};
    co_await loader.run();
    expectLoaded(state);
    CO_ASSERT_EQ(engine_->targetReads, 5);
  }());
}

TEST_F(MgmtdTargetInfoLoaderTest, RejectsBatchFromPreviousLease) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, config_);
    CO_AWAIT_ASSERT_OK(initialize(mgmtd));
    auto &state = MgmtdTestHelper(mgmtd).getState();
    MgmtdTargetInfoLoader loader(state);
    const auto generation = state.loadData()->leaseStartTs;
    engine_->afterTargetRead = [&](size_t read) -> CoTryTask<void> {
      if (read == 2) {
        auto writerLock = co_await state.coScopedLock<"test">();
        state.rcuUpdateData([&](MgmtdData &data) {
          data.leaseStartTs = generation + std::chrono::nanoseconds(1);
          for (uint32_t i = 1; i <= 3; ++i) {
            data.routingInfo.updateTarget(flat::TargetId(i), [](TargetInfo &ti) {
              ti = TargetInfo(ti.base());
              ti.base().nodeId.reset();
              ti.base().diskIndex.reset();
            });
          }
        });
      }
      co_return Void{};
    };
    co_await loader.run();
    CO_ASSERT_EQ(engine_->targetReads, 2);
    for (uint32_t i = 1; i <= 3; ++i) {
      CO_ASSERT_FALSE(target(state, i).locationInitLoaded);
      CO_ASSERT_FALSE(target(state, i).base().nodeId);
    }
    engine_->afterTargetRead = {};
    co_await loader.run();
    expectLoaded(state);
    CO_ASSERT_EQ(engine_->targetReads, 5);
    co_await loader.run();
    CO_ASSERT_EQ(engine_->targetReads, 5);
  }());
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
