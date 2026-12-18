#include <atomic>
#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>

#include "common/kv/mem/MemKVEngine.h"
#include "meta/components/SessionManager.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server {
namespace {

class SessionScanEngine : public kv::MemKVEngine {
 public:
  std::atomic<size_t> calls{0};
  std::atomic<size_t> active{0};
  std::atomic<size_t> peak{0};
  std::atomic<size_t> failAt{0};
  std::atomic<int32_t> requestedLimit{0};
  std::atomic<size_t> readWriteTransactions{0};
  bool emptyMore = false;
  bool yield = false;

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return std::make_unique<Transaction>(*this);
  }

  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    ++readWriteTransactions;
    return kv::MemKVEngine::createReadWriteTransaction();
  }

 private:
  class Transaction : public kv::MemTransaction {
   public:
    explicit Transaction(SessionScanEngine &engine)
        : MemTransaction(engine.getKV()),
          engine_(engine) {}

    CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
      const auto call = ++engine_.calls;
      const auto active = ++engine_.active;
      SCOPE_EXIT { --engine_.active; };
      auto peak = engine_.peak.load();
      while (peak < active && !engine_.peak.compare_exchange_weak(peak, active)) {
      }
      engine_.requestedLimit = limit;
      if (engine_.yield) co_await folly::coro::co_reschedule_on_current_executor;
      if (call == engine_.failAt) co_return makeError(StatusCode::kIOError, "injected session scan failure");
      if (engine_.emptyMore) co_return GetRangeResult{{}, true};
      co_return co_await MemTransaction::getRange(begin, end, limit);
    }

   private:
    SessionScanEngine &engine_;
  };
};

class SessionMgmtdClient : public tests::FakeMgmtdClient {
 public:
  size_t calls = 0;
  bool fail = false;

  CoTryTask<mgmtd::ListClientSessionsRsp> listClientSessions(bool onlyHeartbeats) override {
    ++calls;
    if (fail) co_return makeError(StatusCode::kIOError, "injected heartbeat list failure");
    co_return co_await FakeMgmtdClient::listClientSessions(onlyHeartbeats);
  }
};

}  // namespace

class TestSessionSnapshot : public ::testing::Test {
 protected:
  using TraceLog = analytics::StructuredTraceLog<MetaEventTrace>;
  static TraceLog::Config traceConfig() {
    TraceLog::Config config;
    config.set_enabled(false);
    return config;
  }

  CoTryTask<void> refresh() { return manager_.refreshSnapshot(); }
  CoTask<void> cleanup() { return manager_.cleanupTask(); }
  CoTryTask<void> cleanAt(UtcTime utc, SteadyTime steady) { return manager_.cleanDeadSessions(utc, steady); }
  void markClientDead(Uuid client) {
    manager_.clients_[client] = {SteadyClock::now() - std::chrono::hours(1), UtcTime::now() - 1_h};
  }
  CoTryTask<void> store(const FileSession &session) {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await session.store(*txn));
    co_return co_await txn->commit();
  }
  CoTryTask<void> close(const FileSession &session) {
    auto txn = engine_->createReadWriteTransaction();
    CO_RETURN_ON_ERROR(co_await session.remove(*txn));
    co_return co_await txn->commit();
  }

  SessionManager::Config config_;
  TraceLog::Config traceConfig_ = traceConfig();
  TraceLog trace_{traceConfig_};
  std::shared_ptr<SessionScanEngine> engine_ = std::make_shared<SessionScanEngine>();
  std::shared_ptr<SessionMgmtdClient> mgmtd_ = std::make_shared<SessionMgmtdClient>();
  SessionManager manager_{config_, flat::NodeId(1), engine_, mgmtd_, trace_};
};

TEST_F(TestSessionSnapshot, CompleteScanCountsSessionsAndDeduplicatesInodes) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_TRUE(config_.set_scan_batch(2));
    auto first = ClientId::random();
    auto second = ClientId::random();
    auto now = UtcTime::now();
    for (auto timestamp : {now - 1_s, now + 1_s}) {
      CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1024), first, Uuid::random(), timestamp)));
    }
    CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1024), second, Uuid::random(), now)));
    CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1280), first, Uuid::random(), now)));
    CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1025), second, Uuid::random(), now)));
    CO_ASSERT_OK(co_await store(FileSession::createPrune(first, Uuid::random())));

    CO_ASSERT_FALSE(manager_.snapshot());
    CO_ASSERT_OK(co_await refresh());
    auto snapshot = manager_.snapshot();
    CO_ASSERT_TRUE(snapshot);
    EXPECT_EQ(snapshot->generation, 1);
    EXPECT_EQ(snapshot->sessionCount, 5);
    EXPECT_EQ(snapshot->writingInodes.size(), 3);
    EXPECT_EQ(snapshot->clientTimestamps.size(), 2);
    EXPECT_EQ(snapshot->clientTimestamps.at(first.uuid), now + 1_s);
    EXPECT_TRUE(snapshot->writingInodes.contains(InodeId(1280)));
    EXPECT_FALSE(snapshot->writingInodes.contains(InodeId(-1)));
    EXPECT_EQ(engine_->requestedLimit, 2);
    // Two pages in shard 0; every other shard takes exactly one, without a terminal empty read.
    EXPECT_EQ(engine_->calls, FileSession::kShard + 1);
  }());
}

TEST_F(TestSessionSnapshot, FailedAndIncompleteScansKeepThePreviousGeneration) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = FileSession::create(InodeId(1024), ClientId::random(), Uuid::random());
    CO_ASSERT_OK(co_await store(first));
    engine_->failAt = 7;
    CO_ASSERT_ERROR(co_await refresh(), StatusCode::kIOError);
    CO_ASSERT_FALSE(manager_.snapshot());
    engine_->failAt = 0;
    CO_ASSERT_OK(co_await refresh());
    auto previous = manager_.snapshot();

    CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1025), ClientId::random(), Uuid::random())));
    engine_->failAt = engine_->calls + 7;
    CO_ASSERT_ERROR(co_await refresh(), StatusCode::kIOError);
    EXPECT_EQ(manager_.snapshot(), previous);
    EXPECT_EQ(manager_.snapshot()->sessionCount, 1);

    engine_->failAt = 0;
    engine_->emptyMore = true;
    CO_ASSERT_ERROR(co_await refresh(), StatusCode::kDataCorruption);
    EXPECT_EQ(manager_.snapshot(), previous);
    engine_->emptyMore = false;
    CO_ASSERT_OK(co_await refresh());
    EXPECT_EQ(manager_.snapshot()->generation, previous->generation + 1);
    EXPECT_EQ(manager_.snapshot()->sessionCount, 2);
  }());
}

TEST_F(TestSessionSnapshot, HeartbeatFailuresDoNotBlockPublication) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    mgmtd_->fail = true;
    CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1024), ClientId::random(), Uuid::random())));
    CO_ASSERT_OK(co_await refresh());
    EXPECT_EQ(mgmtd_->calls, 0);
    auto previous = manager_.snapshot();
    co_await cleanup();
    EXPECT_EQ(mgmtd_->calls, 1);
    EXPECT_EQ(manager_.snapshot(), previous);
    co_await cleanup();
    EXPECT_EQ(mgmtd_->calls, 1);  // Maintenance does not reuse a stale generation.

    CO_ASSERT_OK(co_await refresh());
    EXPECT_EQ(manager_.snapshot()->generation, previous->generation + 1);
    co_await cleanup();
    EXPECT_EQ(mgmtd_->calls, 2);
  }());
}

TEST_F(TestSessionSnapshot, CommittedCloseAppearsInTheNextSnapshot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config_.set_enable(false);  // Disabling dead-session pruning still permits snapshot refreshes.
    auto first = FileSession::create(InodeId(1024), ClientId::random(), Uuid::random());
    auto second = FileSession::create(InodeId(1024), ClientId::random(), Uuid::random());
    CO_ASSERT_OK(co_await store(first));
    CO_ASSERT_OK(co_await store(second));
    CO_ASSERT_OK(co_await refresh());
    auto previous = manager_.snapshot();
    CO_ASSERT_OK(co_await close(first));
    CO_ASSERT_OK(co_await refresh());
    EXPECT_EQ(manager_.snapshot()->sessionCount, 1);
    EXPECT_TRUE(manager_.snapshot()->writingInodes.contains(first.inodeId));
    CO_ASSERT_OK(co_await close(second));
    EXPECT_EQ(manager_.snapshot()->sessionCount, 1);
    CO_ASSERT_OK(co_await refresh());
    EXPECT_EQ(manager_.snapshot()->sessionCount, 0);
    EXPECT_TRUE(manager_.snapshot()->writingInodes.empty());
    EXPECT_TRUE(manager_.snapshot()->clientTimestamps.empty());
    EXPECT_EQ(previous->sessionCount, 2);  // Held generations remain immutable.
  }());
}

TEST_F(TestSessionSnapshot, ScanUsesConfiguredConcurrency) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    engine_->yield = true;
    for (uint32_t concurrency : {1, 4}) {
      CO_ASSERT_TRUE(config_.set_scan_concurrent(concurrency));
      engine_->peak = 0;
      CO_ASSERT_OK(co_await refresh());
      EXPECT_EQ(engine_->peak, concurrency);
      EXPECT_EQ(engine_->active, 0);
    }
  }());
}

TEST_F(TestSessionSnapshot, CleanupDoesNotExpireSessionsOpenedAfterTheSnapshot) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    config_.set_session_timeout(1_s);
    auto client = ClientId::random();
    markClientDead(client.uuid);
    auto session = FileSession::create(InodeId(1024), client, Uuid::random());
    CO_ASSERT_OK(co_await store(session));
    // Client liveness came from an earlier scan. Cleanup's newer read sees a fresh open.
    CO_ASSERT_OK(co_await cleanAt(session.timestamp - 1_s, SteadyClock::now()));
    CO_ASSERT_OK(co_await refresh());
    EXPECT_EQ(manager_.snapshot()->sessionCount, 1);
    EXPECT_TRUE(manager_.snapshot()->writingInodes.contains(session.inodeId));
  }());
}

TEST_F(TestSessionSnapshot, PruneRecordsAreLoadedAndRemovedInBatches) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_TRUE(config_.set_prune_batch(2));
    CO_ASSERT_TRUE(config_.set_prune_max_per_round(3));
    auto client = ClientId::random();
    std::vector<Uuid> ids;
    for (size_t i = 0; i < 5; i++) ids.push_back(Uuid::random());
    std::sort(ids.begin(), ids.end());
    for (auto id : ids) {
      CO_ASSERT_OK(co_await store(FileSession::create(InodeId(1024), client, id)));
      CO_ASSERT_OK(co_await store(FileSession::createPrune(client, id)));
    }

    auto remaining = [&]() -> CoTask<std::pair<size_t, size_t>> {
      auto txn = engine_->createReadonlyTransaction();
      auto records = co_await FileSession::listPrunePage(*txn, std::nullopt, ids.size() + 1);
      auto sessions = co_await FileSession::list(*txn, InodeId(1024), true);
      co_return std::pair{records ? records->sessions.size() : SIZE_MAX, sessions ? sessions->size() : SIZE_MAX};
    };

    // The first round handles the 3 smallest records: 3 prunes, then removal in batches of 2 and 1.
    engine_->readWriteTransactions = 0;
    CO_ASSERT_OK(co_await cleanAt(UtcTime::now(), SteadyClock::now()));
    EXPECT_EQ(engine_->readWriteTransactions, 3 + 2);
    EXPECT_EQ((co_await remaining()), std::make_pair(size_t(2), size_t(2)));
    auto txn = engine_->createReadonlyTransaction();
    for (size_t i = 0; i < ids.size(); i++) {
      auto session = co_await FileSession::load(*txn, InodeId(1024), ids[i]);
      CO_ASSERT_OK(session);
      EXPECT_EQ(session->has_value(), i >= 3);
    }

    CO_ASSERT_OK(co_await cleanAt(UtcTime::now(), SteadyClock::now()));
    EXPECT_EQ((co_await remaining()), std::make_pair(size_t(0), size_t(0)));

    // Pages continue strictly after the previous record.
    for (auto id : ids) CO_ASSERT_OK(co_await store(FileSession::createPrune(client, id)));
    std::vector<Uuid> paged;
    std::optional<Uuid> prev;
    while (true) {
      auto page = co_await FileSession::listPrunePage(*engine_->createReadonlyTransaction(), prev, 2);
      CO_ASSERT_OK(page);
      for (auto &session : page->sessions) paged.push_back(session.sessionId);
      if (!page->sessions.empty()) prev = page->sessions.back().sessionId;
      if (!page->hasMore) break;
    }
    EXPECT_EQ(paged, ids);
  }());
}

TEST_F(TestSessionSnapshot, ConfigRejectsInvalidScanLimits) {
  EXPECT_EQ(config_.scan_interval(), 30_s);
  EXPECT_EQ(config_.cleanup_interval(), 1_min);
  EXPECT_EQ(config_.scan_batch(), 4096);
  EXPECT_EQ(config_.scan_concurrent(), 8);
  EXPECT_FALSE(config_.set_scan_interval(0_s));
  EXPECT_FALSE(config_.set_cleanup_interval(0_s));
  EXPECT_FALSE(config_.set_scan_batch(0));
  EXPECT_FALSE(config_.set_scan_batch(65537));
  EXPECT_FALSE(config_.set_scan_concurrent(0));
  EXPECT_FALSE(config_.set_scan_concurrent(FileSession::kShard + 1));
  EXPECT_FALSE(config_.set_prune_batch(0));
  EXPECT_FALSE(config_.set_prune_batch(16385));
  EXPECT_FALSE(config_.set_prune_max_per_round(0));
}

TEST_F(TestSessionSnapshot, LegacyScanWorkersRemainAcceptedWithoutBeingDumped) {
  ASSERT_OK(config_.update(toml::parse(R"(
    [scan_workers]
    coroutines_num = 32
    queue_size = 256
    enable_work_stealing = true
  )")));
  EXPECT_EQ(config_.scan_concurrent(), 8);
  EXPECT_TRUE(config_.isDeprecated("scan_workers.coroutines_num"));
  EXPECT_FALSE(config_.toToml().contains("scan_workers"));
}

}  // namespace hf3fs::meta::server
