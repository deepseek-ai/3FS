#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>

#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"
#include "common/utils/Address.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

using namespace std::chrono_literals;

class EchoServiceImpl : public serde::ServiceWrapper<EchoServiceImpl, Echo> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &, const EchoReq &req) {
    EchoRsp rsp;
    rsp.val = req.val;
    co_return rsp;
  }
  CoTryTask<HelloRsp> hello(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
  CoTryTask<HelloRsp> fail(serde::CallContext &, const HelloReq &) {
    co_return makeError(RPCCode::kInvalidMessageType, "failed");
  }
  CoTryTask<HelloRsp> adminOp(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
};

// Simulates a local port-down event by force-erroring all registered sockets on the
// port, exactly what IBDevice::checkAsyncEvent does on IBV_EVENT_PORT_ERR.
class TestPortDown : public SetupIB {
 protected:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::RDMA);
    server_ = std::make_unique<Server>(serverConfig_);
    server_->addSerdeService(std::make_unique<EchoServiceImpl>());
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->start());

    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
  }

  void TearDown() override {
    if (client_) {
      client_->stopAndJoin();
    }
    if (server_) {
      server_->stopAndJoin();
    }
  }

  Address serverAddr() const { return server_->groups().front()->addressList().front(); }

  static bool waitInvalidated(const TransportPtr &tr, Duration timeout = 5_s) {
    auto deadline = RelativeTime::now() + timeout;
    while (RelativeTime::now() < deadline) {
      if (tr->invalidated()) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  Client::Config clientConfig_;
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
  std::unique_ptr<Client> client_;
};

TEST_F(TestPortDown, IdleSocketErroredImmediately) {
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);
    auto t0 = *result;
    auto *ibSocket = t0->ibSocket();
    CO_ASSERT_NE(ibSocket, nullptr);
    CO_ASSERT_FALSE(t0->invalidated());

    // Simulate a port-down event on the local port used by this socket. The idle
    // transport must observe the failure immediately (flushed recv WRs), without any
    // request in flight.
    auto closed = ibSocket->device()->closeSocketsOnPort(ibSocket->port().portNum());
    CO_ASSERT_GT(closed, 0);
    CO_ASSERT_TRUE(waitInvalidated(t0));
  }));
}

TEST_F(TestPortDown, InFlightRequestFailsFast) {
  auto addr = serverAddr();
  auto ctx = client_->serdeCtx(addr);
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    // Establish the connection and locate the local port it uses.
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);
    auto t0 = *result;
    auto *ibSocket = t0->ibSocket();
    CO_ASSERT_NE(ibSocket, nullptr);

    // Freeze the server so the request stays in flight, then bring the port down.
    server_->setFrozen(true);

    Echo<> echo;
    net::UserRequestOptions options;
    options.timeout = 30_s;  // the request must fail long before this timeout
    EchoReq req;
    req.val = "foo";

    auto begin = RelativeTime::now();
    auto future =
        folly::coro::co_invoke([&]() -> CoTask<Result<EchoRsp>> { co_return co_await echo.echo(ctx, req, &options); })
            .scheduleOn(&client_->tpg().procThreadPool().randomPick())
            .start();

    // Give the request a moment to be sent, then simulate the port-down event.
    co_await folly::coro::sleep(200ms);
    ibSocket->device()->closeSocketsOnPort(ibSocket->port().portNum());

    auto rsp = co_await std::move(future);
    auto elapsed = RelativeTime::now() - begin;
    CO_ASSERT_TRUE(rsp.hasError());
    CO_ASSERT_LT(elapsed, 10_s);  // woken by the transport failure, not the RPC timeout

    server_->setFrozen(false);
  }));
}

TEST_F(TestPortDown, ReconnectAfterPortRecovery) {
  auto addr = serverAddr();
  auto &ioWorker = client_->ioWorker();

  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto result = co_await ioWorker.acquireTransport(addr, 5_s);
    CO_ASSERT_OK(result);
    auto t0 = *result;
    auto *ibSocket = t0->ibSocket();
    CO_ASSERT_NE(ibSocket, nullptr);

    ibSocket->device()->closeSocketsOnPort(ibSocket->port().portNum());
    CO_ASSERT_TRUE(waitInvalidated(t0));

    // The port is actually still active (we only simulated the socket-level part of the
    // event), so a subsequent RPC reconnects and succeeds.
    auto ctx = client_->serdeCtx(addr);
    Echo<> echo;
    EchoReq req;
    req.val = "foo";
    net::UserRequestOptions options;
    options.timeout = 5_s;
    auto rsp = co_await echo.echo(ctx, req, &options);
    CO_ASSERT_OK(rsp);
    CO_ASSERT_EQ(rsp->val, "foo");
  }));
}

}  // namespace
}  // namespace hf3fs::net::test
