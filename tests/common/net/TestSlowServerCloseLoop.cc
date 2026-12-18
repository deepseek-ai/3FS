// Tests for the "RPC timeout -> closeIB -> reconnect" dead loop over RDMA.
// Uses Transport::closeIBInvocationCount() to track IB socket teardowns.
#include <atomic>
#include <chrono>
#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/net/Transport.h"
#include "common/net/ib/IBConnectService.h"
#include "common/serde/ClientContext.h"
#include "common/utils/Address.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"
#include "tests/common/net/ib/SetupIB.h"

DEFINE_uint32(slow_echo_handler_delay_ms, 250, "server-side delay per echo() request, ms");
DEFINE_uint32(slow_echo_per_call_timeout_ms,
              200,
              "client per-call timeout (matches kvcache read_retry init_wait_time)");
DEFINE_uint32(slow_echo_concurrent_callers, 128, "concurrent caller coroutines");
DEFINE_uint32(slow_echo_calls_per_caller, 4, "RPCs per caller coroutine");
DEFINE_uint32(slow_connect_concurrent_callers, 128, "concurrent caller coroutines for slow-connect test");
DEFINE_uint32(slow_connect_calls_per_caller, 16, "RPCs per caller coroutine for slow-connect test");

namespace hf3fs::net::test {

using namespace std::chrono_literals;

// Echo service with configurable per-request delay. Responds immediately when delay is 0.
class DelayableEchoService : public serde::ServiceWrapper<DelayableEchoService, Echo> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &, const EchoReq &req) {
    if (FLAGS_slow_echo_handler_delay_ms > 0) {
      co_await folly::coro::sleep(std::chrono::milliseconds(FLAGS_slow_echo_handler_delay_ms));
    }
    EchoRsp rsp;
    rsp.val = req.val;
    co_return rsp;
  }
  CoTryTask<HelloRsp> hello(serde::CallContext &, const HelloReq &) {
    co_return makeError(RPCCode::kInvalidMessageType, "unused");
  }
  CoTryTask<HelloRsp> fail(serde::CallContext &, const HelloReq &) {
    co_return makeError(RPCCode::kInvalidMessageType, "unused");
  }
  CoTryTask<HelloRsp> adminOp(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
};

// Result of a concurrent RPC run.
struct RunResult {
  uint32_t totalCalls{0};
  uint32_t ok{0};
  uint32_t timeout{0};
  uint32_t connectTimeout{0};
  uint32_t otherError{0};
  uint64_t closes{0};
  std::chrono::milliseconds elapsed{0};

  std::string describe() const {
    return fmt::format("total={} ok={} timeout={} conn_to={} other={} closes={} elapsed={}ms",
                       totalCalls,
                       ok,
                       timeout,
                       connectTimeout,
                       otherError,
                       closes,
                       elapsed.count());
  }
};

class TestCloseLoop : public ::testing::Test {
 public:
  static void SetUpTestSuite() { SetupIB::SetUpTestSuite(); }

  void TearDown() override {
    client_.stopAndJoin();
    server_.stopAndJoin();
  }

 protected:
  // Start server with the DelayableEchoService.
  void startServer() {
    server_.addSerdeService(std::make_unique<DelayableEchoService>());
    ASSERT_OK(server_.setup());
    ASSERT_OK(server_.start());
  }

  Address serverAddr() { return server_.groups().front()->addressList().front(); }

  // Warm up: one RPC with large timeout to establish the IB connection.
  void warmUp() {
    net::UserRequestOptions opt;
    opt.timeout = Duration(5_s);
    auto ctx = client_.serdeCtx(serverAddr());
    Echo<> echoCli;
    EchoReq req;
    req.val = "warmup";
    ASSERT_OK(folly::coro::blockingWait(echoCli.echo(ctx, req, &opt)));
  }

  // Run concurrent RPCs and collect results.
  RunResult runConcurrentRPCs(Duration perCallTimeout,
                              uint32_t callers,
                              uint32_t callsPerCaller,
                              std::optional<bool> closeTransportOnTimeout = std::nullopt) {
    Transport::resetCloseIBInvocationCount();

    std::atomic<uint32_t> okCount{0};
    std::atomic<uint32_t> timeoutCount{0};
    std::atomic<uint32_t> connectTimeoutCount{0};
    std::atomic<uint32_t> otherErrorCount{0};

    net::UserRequestOptions opt;
    opt.timeout = perCallTimeout;
    opt.closeTransportOnTimeout = closeTransportOnTimeout;
    auto ctx = client_.serdeCtx(serverAddr());

    auto caller = [&]() -> CoTask<void> {
      Echo<> echoCli;
      for (uint32_t i = 0; i < callsPerCaller; ++i) {
        EchoReq req;
        req.val = "x";
        auto result = co_await echoCli.echo(ctx, req, &opt);
        if (result.hasError()) {
          auto code = result.error().code();
          if (code == RPCCode::kTimeout) {
            timeoutCount.fetch_add(1, std::memory_order_relaxed);
          } else if (code == RPCCode::kConnectTimeout) {
            connectTimeoutCount.fetch_add(1, std::memory_order_relaxed);
          } else {
            otherErrorCount.fetch_add(1, std::memory_order_relaxed);
          }
        } else {
          okCount.fetch_add(1, std::memory_order_relaxed);
        }
      }
      co_return;
    };

    auto startTime = std::chrono::steady_clock::now();

    folly::CPUThreadPoolExecutor exec(16);
    std::vector<folly::SemiFuture<folly::Unit>> tasks;
    tasks.reserve(callers);
    for (uint32_t i = 0; i < callers; ++i) {
      tasks.emplace_back(caller().scheduleOn(folly::Executor::getKeepAliveToken(exec)).start());
    }
    folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
    exec.join();

    RunResult r;
    r.totalCalls = callers * callsPerCaller;
    r.ok = okCount.load();
    r.timeout = timeoutCount.load();
    r.connectTimeout = connectTimeoutCount.load();
    r.otherError = otherErrorCount.load();
    r.closes = Transport::closeIBInvocationCount();
    r.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime);
    return r;
  }

  Client::Config clientConfig_;
  Client client_{clientConfig_};

  Server::Config serverConfig_;
  bool initServerConfig_ = [this] {
    serverConfig_.groups(0).set_network_type(Address::RDMA);
    return true;
  }();
  Server server_{serverConfig_};
};

// Post-send timeout loop: server delay (250ms) > client timeout (200ms).
// Connection is pre-warmed. Every RPC times out after sending, triggering closeIB.
TEST_F(TestCloseLoop, CloseIBOnEveryPostSendTimeout) {
  startServer();
  client_.start();
  ASSERT_TRUE(serverAddr().isRDMA());
  warmUp();

  auto r = runConcurrentRPCs(Duration(std::chrono::milliseconds(FLAGS_slow_echo_per_call_timeout_ms)),
                             FLAGS_slow_echo_concurrent_callers,
                             FLAGS_slow_echo_calls_per_caller);

  XLOGF(INFO, "CloseIBOnEveryPostSendTimeout: {}", r.describe());

  EXPECT_EQ(r.ok + r.timeout + r.connectTimeout + r.otherError, r.totalCalls);
  // server_delay > per_call_timeout: all RPCs must timeout post-send.
  EXPECT_EQ(r.ok, 0u);
  EXPECT_EQ(r.otherError, 0u);
  EXPECT_EQ(r.timeout, r.totalCalls);
  EXPECT_EQ(r.connectTimeout, 0u);
  // Each post-send kTimeout triggers closeIB.
  EXPECT_EQ(r.closes, r.timeout);
}

// Same post-send timeout loop, but with closeTransportOnTimeout disabled (two-sided message
// RPCs like mgmtd): every RPC still times out, but the transport is kept -> zero closeIB calls.
TEST_F(TestCloseLoop, KeepTransportWhenCloseOnTimeoutDisabled) {
  startServer();
  client_.start();
  ASSERT_TRUE(serverAddr().isRDMA());
  warmUp();

  auto r = runConcurrentRPCs(Duration(std::chrono::milliseconds(FLAGS_slow_echo_per_call_timeout_ms)),
                             FLAGS_slow_echo_concurrent_callers,
                             FLAGS_slow_echo_calls_per_caller,
                             /*closeTransportOnTimeout=*/false);

  XLOGF(INFO, "KeepTransportWhenCloseOnTimeoutDisabled: {}", r.describe());

  EXPECT_EQ(r.ok + r.timeout + r.connectTimeout + r.otherError, r.totalCalls);
  EXPECT_EQ(r.ok, 0u);
  EXPECT_EQ(r.otherError, 0u);
  EXPECT_EQ(r.timeout, r.totalCalls);
  // Timeouts must not tear down the transport.
  EXPECT_EQ(r.closes, 0u);
}

// Control: sufficient timeout -> all RPCs succeed, zero closeIB calls.
TEST_F(TestCloseLoop, NoCloseIBWhenTimeoutSufficient) {
  startServer();
  client_.start();
  warmUp();

  auto r = runConcurrentRPCs(Duration(std::chrono::milliseconds(FLAGS_slow_echo_handler_delay_ms * 4 + 200)),
                             FLAGS_slow_echo_concurrent_callers,
                             FLAGS_slow_echo_calls_per_caller);

  XLOGF(INFO, "NoCloseIBWhenTimeoutSufficient: {}", r.describe());

  EXPECT_EQ(r.ok, r.totalCalls);
  EXPECT_EQ(r.closes, 0u);
}

// Slow-connect scenario: injected RDMA handshake delay [0, 1500)ms exceeds 100ms per-call timeout.
// Handler delay is 0. Regression test for ConnectionManager: acquire() returns kConnectTimeout
// without closing the IB socket; connectLoop completes in the background.
TEST_F(TestCloseLoop, NoCloseIBOnConnectTimeout) {
  // Disable handler delay; only connect is slow.
  auto savedDelay = FLAGS_slow_echo_handler_delay_ms;
  FLAGS_slow_echo_handler_delay_ms = 0;
  auto restoreDelay = folly::makeGuard([savedDelay] { FLAGS_slow_echo_handler_delay_ms = savedDelay; });

  startServer();

  // Inject random connect delay [0, 1500)ms; per-call timeout is 100ms.
  IBConnectService::delayMs() = 1500;
  auto restoreInject = folly::makeGuard([] { IBConnectService::delayMs() = 0; });

  client_.start();
  ASSERT_TRUE(serverAddr().isRDMA());

  auto r =
      runConcurrentRPCs(Duration(100_ms), FLAGS_slow_connect_concurrent_callers, FLAGS_slow_connect_calls_per_caller);

  XLOGF(INFO, "NoCloseIBOnConnectTimeout: {}", r.describe());

  EXPECT_EQ(r.ok + r.timeout + r.connectTimeout + r.otherError, r.totalCalls);
  // acquire() returns kConnectTimeout without sending -> no closeIB.
  EXPECT_EQ(r.closes, 0u);
  // No request is sent on a half-built transport -> no post-send timeouts.
  EXPECT_EQ(r.timeout, 0u);
  EXPECT_EQ(r.otherError, 0u);
}

}  // namespace hf3fs::net::test
