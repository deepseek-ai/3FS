#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <limits>
#include <thread>

#include "common/net/Client.h"
#include "common/net/RequestStatus.h"
#include "common/net/Server.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::net::test {
namespace {

constexpr uint64_t kCurrentRequest = std::numeric_limits<uint64_t>::max();

class ReverseRequestStatus : public serde::ServiceWrapper<ReverseRequestStatus, RequestStatus> {
 public:
  CoTryTask<RequestStatusRsp> query(serde::CallContext &ctx, const RequestStatusReq &req) {
    lastUuid = ctx.packet().uuid;
    const bool delayed = delay.load();
    if (delayed) {
      // Both endpoints share this process's waiter. Expire the original call
      // only after it reaches the handler, before making the reverse query.
      Waiter::instance().timeout(ctx.packet().uuid);
      co_await release;
    }
    UserRequestOptions options;
    options.timeout = 2_s;
    options.closeTransportOnTimeout = false;
    options.sendRetryTimes = 0;
    serde::ClientContext reverseCtx(ctx.transport());
    RequestStatusReq query{req.uuid == kCurrentRequest ? ctx.packet().uuid : req.uuid};
    auto result = co_await RequestStatus<>::query(reverseCtx, query, &options);
    if (delayed) {
      delayedResult = result;
      finished.post();
    }
    co_return result;
  }

  std::atomic<uint64_t> lastUuid{0};
  std::atomic<bool> delay{false};
  folly::coro::Baton release;
  folly::coro::Baton finished;
  std::optional<Result<RequestStatusRsp>> delayedResult;
};

class TestRequestStatus : public ::testing::Test {
 protected:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::TCP);
    server_ = std::make_unique<Server>(serverConfig_);
    service_ = std::make_shared<ReverseRequestStatus>();
    ASSERT_OK(server_->addSerdeService(service_));
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
  }

  void TearDown() override {
    if (service_) {
      service_->release.post();
    }
    if (client_) {
      client_->stopAndJoin();
    }
    if (server_) {
      server_->stopAndJoin();
    }
  }

  Address serverAddr() const { return server_->groups().front()->addressList().front(); }

  Client::Config clientConfig_;
  Server::Config serverConfig_;
  std::shared_ptr<ReverseRequestStatus> service_;
  std::unique_ptr<Server> server_;
  std::unique_ptr<Client> client_;
};

TEST_F(TestRequestStatus, ReportsPendingAndCompletedRequests) {
  auto ctx = client_->serdeCtx(serverAddr());
  auto pending = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{kCurrentRequest}));
  ASSERT_OK(pending);
  EXPECT_TRUE(pending->pending);

  auto completedUuid = service_->lastUuid.load();
  auto completed = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{completedUuid}));
  ASSERT_OK(completed);
  EXPECT_FALSE(completed->pending);
}

TEST_F(TestRequestStatus, RequiresOriginalConnectionAndLiveWaiter) {
  auto transport = folly::coro::blockingWait(client_->ioWorker().acquireTransport(serverAddr(), 2_s));
  ASSERT_OK(transport);
  auto ctx = client_->serdeCtx(serverAddr());

  Waiter::Item item;
  auto uuid = Waiter::instance().bind(item);
  SCOPE_EXIT { Waiter::instance().sendFail(uuid); };

  auto unbound = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{uuid}));
  ASSERT_OK(unbound);
  EXPECT_FALSE(unbound->pending);

  ASSERT_TRUE(Waiter::instance().setTransport(uuid, *transport));
  auto pending = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{uuid}));
  ASSERT_OK(pending);
  EXPECT_TRUE(pending->pending);

  Client otherClient(clientConfig_);
  ASSERT_OK(otherClient.start());
  auto otherCtx = otherClient.serdeCtx(serverAddr());
  auto differentConnection = folly::coro::blockingWait(RequestStatus<>::query(otherCtx, RequestStatusReq{uuid}));
  ASSERT_OK(differentConnection);
  EXPECT_FALSE(differentConnection->pending);

  Waiter::instance().sendFail(uuid);
  auto failed = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{uuid}));
  ASSERT_OK(failed);
  EXPECT_FALSE(failed->pending);
}

TEST_F(TestRequestStatus, ReportsTimeoutOverSurvivingConnection) {
  auto transport = folly::coro::blockingWait(client_->ioWorker().acquireTransport(serverAddr(), 2_s));
  ASSERT_OK(transport);
  auto ctx = client_->serdeCtx(serverAddr());
  service_->delay = true;
  UserRequestOptions options;
  options.timeout = 10_s;
  options.closeTransportOnTimeout = false;
  auto result = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{kCurrentRequest}, &options));
  service_->release.post();
  ASSERT_ERROR(result, RPCCode::kTimeout);

  auto deadline = RelativeTime::now() + 5_s;
  while (!service_->finished.ready() && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(service_->finished.ready());
  ASSERT_TRUE(service_->delayedResult.has_value());
  ASSERT_OK(*service_->delayedResult);
  EXPECT_FALSE(service_->delayedResult->value().pending);
  EXPECT_FALSE((*transport)->invalidated());

  service_->delay = false;
  auto pending = folly::coro::blockingWait(RequestStatus<>::query(ctx, RequestStatusReq{kCurrentRequest}));
  ASSERT_OK(pending);
  EXPECT_TRUE(pending->pending);
  auto reused = folly::coro::blockingWait(client_->ioWorker().acquireTransport(serverAddr(), 2_s));
  ASSERT_OK(reused);
  EXPECT_EQ(*reused, *transport);
}

}  // namespace
}  // namespace hf3fs::net::test
