#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <future>
#include <thread>

#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "client/mgmtd/MgmtdClientForServer.h"
#include "common/monitor/Monitor.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::client::tests {
namespace {

struct RefreshState {
  folly::coro::Baton release;
  std::vector<flat::RoutingInfoVersion> requestedVersions;
  flat::RoutingInfoVersion version{0};
  int completed = 0;
  bool fail = false;
};

class GatedRefreshStub : public mgmtd::DummyMgmtdServiceStub {
 public:
  explicit GatedRefreshStub(RefreshState &state)
      : state_(state) {}

  CoTryTask<mgmtd::GetRoutingInfoRsp> getRoutingInfo(const mgmtd::GetRoutingInfoReq &req, bool) override {
    state_.requestedVersions.push_back(req.routingInfoVersion);
    co_await state_.release;
    ++state_.completed;
    if (state_.fail) co_return makeError(StatusCode::kInvalidArg, "injected refresh failure");
    auto info = std::make_shared<flat::RoutingInfo>();
    info->routingInfoVersion = ++state_.version;
    co_return mgmtd::GetRoutingInfoRsp::create(std::move(info));
  }

 private:
  RefreshState &state_;
};

class RefreshStubFactory : public MgmtdClient::MgmtdStubFactory {
 public:
  explicit RefreshStubFactory(RefreshState &state)
      : state_(state) {}

  std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList addrs) override {
    auto stub = std::make_unique<GatedRefreshStub>(state_);
    stub->set_getPrimaryMgmtdFunc([addr = addrs.front()](const mgmtd::GetPrimaryMgmtdReq &) {
      flat::PersistentNodeInfo primary;
      primary.nodeId = flat::NodeId(1);
      primary.serviceGroups.push_back(flat::ServiceGroupInfo{{"Mgmtd"}, {addr}});
      return mgmtd::GetPrimaryMgmtdRsp::create(std::move(primary));
    });
    return stub;
  }

 private:
  RefreshState &state_;
};

// Pause scheduling while async admission holds its mutex.
class GatedManualExecutor : public folly::ManualExecutor {
 public:
  void add(folly::Func func) override {
    if (blockNextAdd.exchange(false)) {
      entered.set_value();
      release.get_future().wait();
    }
    folly::ManualExecutor::add(std::move(func));
  }

  std::atomic<bool> blockNextAdd{false};
  std::promise<void> entered;
  std::promise<void> release;
};

class MgmtdClientAsyncRefreshTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_work_queue_size(1);
    config_.set_mgmtd_server_addresses({net::Address::from("TCP://127.0.0.1:8000").value()});
    client_ = std::make_shared<MgmtdClient>("test", std::make_unique<RefreshStubFactory>(state_), config_);
  }

  void TearDown() override {
    state_.release.post();
    drainExecutors();
    auto stopped = client_->stop().scheduleOn(&executor_).start();
    drainExecutors();
    ASSERT_TRUE(stopped.isReady());
    std::move(stopped).get();
  }

  template <typename T>
  auto startCaller(CoTask<T> task) {
    auto result = std::move(task).scheduleOn(&callerExecutor_).start();
    // Run the caller without advancing background work.
    callerExecutor_.drain();
    return result;
  }

  void drainExecutors() {
    while (true) {
      auto background = executor_.drain();
      auto callers = callerExecutor_.drain();
      if (background == 0 && callers == 0) break;
    }
  }

  void completeRefreshes() {
    state_.release.post();
    drainExecutors();
    state_.release.reset();
  }

  void expectAdmitted(CoTryTask<void> task) { ASSERT_OK(folly::coro::blockingWait(std::move(task))); }

  std::map<std::pair<String, String>, double> collectRefreshCounts() {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    std::map<std::pair<String, String>, double> counts;
    for (const auto &sample : samples) {
      if (sample.name != "MgmtdClient.RefreshRoutingInfoCount" || !sample.isNumber()) continue;
      auto reason = sample.tags.find("instance");
      auto force = sample.tags.find("tag");
      if (reason != sample.tags.end() && force != sample.tags.end()) {
        counts[{reason->second, force->second}] += sample.number();
      }
    }
    return counts;
  }

  MgmtdClient::Config config_;
  RefreshState state_;
  GatedManualExecutor executor_;
  folly::ManualExecutor callerExecutor_;
  std::shared_ptr<MgmtdClient> client_;
};

TEST_F(MgmtdClientAsyncRefreshTest, RefreshLifecycle) {
  for (bool async : {false, true}) {
    ASSERT_ERROR(folly::coro::blockingWait(client_->refreshRoutingInfo(false, "before_start", async)),
                 MgmtdClientCode::kExit);
  }
  folly::coro::blockingWait(client_->start(&executor_, false));
  MgmtdClientForClient clientView(client_);
  MgmtdClientForAdmin adminView(client_);
  MgmtdClientForServer serverView(client_);
  int notifications = 0;
  ASSERT_TRUE(adminView.addRoutingInfoListener("test", [&](auto) { ++notifications; }));
  SCOPE_EXIT { adminView.removeRoutingInfoListener("test"); };

  // Unstarted coroutines do nothing; sync requests can fill the queue.
  { auto unstarted = clientView.refreshRoutingInfo(false, "unstarted", true); }
  executor_.drain();
  EXPECT_TRUE(state_.requestedVersions.empty());
  auto sync = startCaller(clientView.refreshRoutingInfo(false));
  ASSERT_ERROR(folly::coro::blockingWait(adminView.refreshRoutingInfo(false)), MgmtdClientCode::kWorkQueueFull);
  executor_.drain();
  ASSERT_FALSE(sync.isReady());
  collectRefreshCounts();

  // Async admission preserves the first request's arguments.
  String reason = "owned_reason";
  ASSERT_OK(serverView.triggerRoutingInfoRefresh(reason));
  reason.assign(reason.size(), 'x');
  expectAdmitted(adminView.refreshRoutingInfo(true, "skipped_queued", true));
  EXPECT_EQ(state_.completed, 0);
  completeRefreshes();
  ASSERT_TRUE(sync.isReady());
  ASSERT_OK(std::move(sync).get());
  ASSERT_EQ(state_.requestedVersions,
            (std::vector<flat::RoutingInfoVersion>{flat::RoutingInfoVersion(0), flat::RoutingInfoVersion(1)}));
  EXPECT_EQ(notifications, 2);
  EXPECT_EQ(clientView.getRoutingInfo(), adminView.getRoutingInfo());

  // Force is preserved; overlapping refreshes are skipped.
  expectAdmitted(adminView.refreshRoutingInfo(true, "forced", true));
  expectAdmitted(clientView.refreshRoutingInfo(false, "skipped_normal", true));
  executor_.drain();
  expectAdmitted(clientView.refreshRoutingInfo(false, "skipped_running", true));
  ASSERT_EQ(state_.requestedVersions.size(), 3);
  EXPECT_EQ(state_.requestedVersions.back(), flat::RoutingInfoVersion(0));
  EXPECT_EQ(state_.completed, 2);
  completeRefreshes();
  EXPECT_EQ(notifications, 3);
  auto counts = collectRefreshCounts();
  EXPECT_EQ((counts[{"owned_reason", "normal"}]), 1);
  EXPECT_EQ((counts[{"forced", "force"}]), 1);
  EXPECT_EQ(counts.size(), 2);

  // Both modes recover; only sync callers receive RPC errors.
  for (bool async : {false, true}) {
    SCOPED_TRACE(async);
    auto previous = clientView.getRoutingInfo();
    state_.fail = true;
    auto failed = startCaller(adminView.refreshRoutingInfo(false, "failure", async));
    executor_.drain();
    EXPECT_EQ(failed.isReady(), async);
    completeRefreshes();
    ASSERT_TRUE(failed.isReady());
    if (async)
      ASSERT_OK(std::move(failed).get());
    else
      ASSERT_ERROR(std::move(failed).get(), StatusCode::kInvalidArg);
    EXPECT_EQ(clientView.getRoutingInfo(), previous);
    state_.fail = false;
    expectAdmitted(clientView.refreshRoutingInfo(false, "recovery", true));
    completeRefreshes();
    ASSERT_TRUE(clientView.getRoutingInfo());
    EXPECT_GT(clientView.getRoutingInfo()->raw()->routingInfoVersion, previous->raw()->routingInfoVersion);
  }

  // Async queue-full failures leave later refreshes admissible.
  auto completed = state_.completed;
  auto first = startCaller(clientView.refreshRoutingInfo(false));
  executor_.drain();
  auto second = startCaller(adminView.refreshRoutingInfo(false));
  ASSERT_OK(serverView.triggerRoutingInfoRefresh("queue_full"));
  executor_.drain();
  EXPECT_FALSE(first.isReady());
  EXPECT_FALSE(second.isReady());
  completeRefreshes();
  ASSERT_TRUE(first.isReady());
  ASSERT_TRUE(second.isReady());
  ASSERT_OK(std::move(first).get());
  ASSERT_OK(std::move(second).get());
  EXPECT_EQ(state_.completed, completed + 2);
  ASSERT_OK(serverView.triggerRoutingInfoRefresh("after_queue_full"));
  completeRefreshes();
  EXPECT_EQ(state_.completed, completed + 3);
}

TEST_F(MgmtdClientAsyncRefreshTest, ContentionAndShutdown) {
  folly::coro::blockingWait(client_->start(&executor_, false));
  executor_.drain();
  // Busy admission skips concurrent requests.
  executor_.blockNextAdd = true;
  auto starting = std::async(std::launch::async, [&] {
    return folly::coro::blockingWait(client_->refreshRoutingInfo(false, "first", true));
  });
  executor_.entered.get_future().wait();
  auto caller = std::async(std::launch::async,
                           [&] { return folly::coro::blockingWait(client_->refreshRoutingInfo(false, "busy", true)); });
  auto status = caller.wait_for(std::chrono::seconds(1));
  executor_.release.set_value();
  ASSERT_OK(starting.get());
  ASSERT_OK(caller.get());
  ASSERT_EQ(status, std::future_status::ready);
  executor_.drain();
  ASSERT_EQ(state_.requestedVersions.size(), 1);

  // Wrappers share one pending refresh.
  MgmtdClientForClient clientView(client_);
  MgmtdClientForAdmin adminView(client_);
  ICommonMgmtdClient *views[] = {&clientView, &adminView};
  std::promise<void> start;
  auto ready = start.get_future().share();
  std::vector<std::thread> callers;
  for (int i = 0; i < 16; ++i) {
    callers.emplace_back([&, i] {
      ready.wait();
      expectAdmitted(views[i % 2]->refreshRoutingInfo(false, "concurrent", true));
    });
  }
  start.set_value();
  for (auto &thread : callers) thread.join();
  executor_.drain();
  ASSERT_EQ(state_.requestedVersions.size(), 1);
  EXPECT_EQ(state_.completed, 0);

  // Stop drains running or queued refreshes and allows restart.
  for (bool queued : {false, true}) {
    SCOPED_TRACE(queued);
    auto completed = state_.completed;
    if (queued) expectAdmitted(clientView.refreshRoutingInfo(false, "queued_before_stop", true));
    auto stopped = startCaller(client_->stop());
    executor_.drain();
    EXPECT_FALSE(stopped.isReady());
    EXPECT_EQ(state_.completed, completed);
    ASSERT_ERROR(folly::coro::blockingWait(adminView.refreshRoutingInfo(false, "stopping", true)),
                 MgmtdClientCode::kExit);
    // Sync requests remain admissible until the queue closes.
    auto duringStop = startCaller(adminView.refreshRoutingInfo(false, "during_stop"));
    EXPECT_FALSE(duringStop.isReady());
    completeRefreshes();
    ASSERT_TRUE(duringStop.isReady());
    ASSERT_OK(std::move(duringStop).get());
    ASSERT_TRUE(stopped.isReady());
    std::move(stopped).get();
    EXPECT_EQ(state_.completed, completed + 2);
    for (bool async : {false, true}) {
      ASSERT_ERROR(folly::coro::blockingWait(clientView.refreshRoutingInfo(false, "stopped", async)),
                   MgmtdClientCode::kExit);
    }
    folly::coro::blockingWait(client_->start(&executor_, false));
  }
  expectAdmitted(clientView.refreshRoutingInfo(false, "after_restart", true));
  completeRefreshes();
  EXPECT_EQ(state_.completed, 5);
}

}  // namespace
}  // namespace hf3fs::client::tests
