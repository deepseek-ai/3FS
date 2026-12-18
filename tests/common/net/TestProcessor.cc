#include <atomic>
#include <cstdint>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <folly/synchronization/Baton.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/net/Client.h"
#include "common/net/Network.h"
#include "common/net/Server.h"
#include "common/serde/MessagePacket.h"
#include "common/serde/Service.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "fbs/core/user/User.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/Echo.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

class EchoServiceImpl : public serde::ServiceWrapper<EchoServiceImpl, Echo> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &ctx, const EchoReq &) {
    co_await folly::coro::sleep(50ms);
    co_return EchoRsp{};
  }
  CoTryTask<HelloRsp> hello(serde::CallContext &ctx, const HelloReq &) { co_return HelloRsp{}; }
  CoTryTask<HelloRsp> fail(serde::CallContext &ctx, const HelloReq &) { co_return HelloRsp{}; }
  CoTryTask<HelloRsp> adminOp(serde::CallContext &ctx, const HelloReq &) { co_return HelloRsp{}; }

  Status onError(Status status) {
    ++error_;
    return status;
  }

  uint32_t error() { return error_; }

 private:
  std::atomic<uint32_t> error_ = 0;
};

// Echo service whose echo method sleeps for the milliseconds encoded in req.val, and which counts
// invocations, business-layer expiry observations (CallContext::isExpired) and kRequestExpired
// refusals (via the service onError hook).
class SleepEchoServiceImpl : public serde::ServiceWrapper<SleepEchoServiceImpl, Echo> {
 public:
  CoTryTask<EchoRsp> echo(serde::CallContext &ctx, const EchoReq &req) {
    ++processed_;
    if (ctx.isExpired()) {
      ++sawExpired_;
    }
    if (!req.val.empty()) {
      co_await folly::coro::sleep(std::chrono::milliseconds(std::stoi(req.val)));
    }
    co_return EchoRsp{};
  }
  CoTryTask<HelloRsp> hello(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
  CoTryTask<HelloRsp> fail(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }
  CoTryTask<HelloRsp> adminOp(serde::CallContext &, const HelloReq &) { co_return HelloRsp{}; }

  Status onError(Status status) {
    if (status.code() == RPCCode::kRequestExpired) {
      ++expired_;
    } else {
      ++otherErrors_;
    }
    return status;
  }

  uint32_t processed() const { return processed_; }
  uint32_t sawExpired() const { return sawExpired_; }
  uint32_t expired() const { return expired_; }
  uint32_t otherErrors() const { return otherErrors_; }

 private:
  std::atomic<uint32_t> processed_ = 0;
  std::atomic<uint32_t> sawExpired_ = 0;
  std::atomic<uint32_t> expired_ = 0;
  std::atomic<uint32_t> otherErrors_ = 0;
};

struct UidEchoReq {
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(hold, false);
};

SERDE_SERVICE(UidEcho, 90) {
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(echo, 1, UidEchoReq, uint32_t);
  SERDE_SERVICE_METHOD(check, 2, UidEchoReq, uint32_t);
};

class UidEchoServiceImpl : public serde::ServiceWrapper<UidEchoServiceImpl, UidEcho> {
 public:
  CoTryTask<uint32_t> echo(serde::CallContext &, const UidEchoReq &req) {
    if (req.hold) {
      started.post();
      co_await release;
    }
    co_return req.userInfo.uid.toUnderType();
  }

  CoTryTask<uint32_t> check(serde::CallContext &ctx, const UidEchoReq &req) {
    ++checks;
    sawDeadline = ctx.remainingTime().has_value();
    co_return req.userInfo.uid.toUnderType();
  }

  folly::Baton<> started;
  folly::coro::Baton release;
  std::atomic<uint32_t> checks{};
  std::atomic<bool> sawDeadline{};
};

}  // namespace

TEST(TestProcessorUidAdmission, AutomaticallySharesUidBudgetAcrossMethods) {
  DynamicCoroutinesPool::Config poolConfig;
  poolConfig.set_threads_num(2);
  poolConfig.set_coroutines_num(2);
  auto &qos = poolConfig.uid_qos();
  qos.set_enabled(true);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\ncoroutine_ratio = 0.5\nqueue_ratio = 0.0"}));
  DynamicCoroutinesPool pool(poolConfig, "UidEchoPool");
  ASSERT_OK(pool.start());

  Server::Config serverConfig;
  serverConfig.groups(0).set_network_type(Address::TCP);
  Server server(serverConfig);
  ASSERT_OK(server.setup());
  auto service = std::make_shared<UidEchoServiceImpl>();
  ASSERT_OK(server.addSerdeService(service));
  server.groups().front()->setCoroutinesPoolGetter(
      [&pool](const serde::MessagePacket<> &packet) -> DynamicCoroutinesPool * {
        return packet.serviceId == UidEcho<>::kServiceID ? &pool : nullptr;
      });
  ASSERT_OK(server.start());

  Client::Config clientConfig;
  clientConfig.set_default_timeout(5_s);
  clientConfig.set_default_log_long_running_threshold(Duration::zero());
  Client client(clientConfig);
  ASSERT_OK(client.start());
  auto ctx = client.serdeCtx(server.groups().front()->addressList().front());
  folly::CPUThreadPoolExecutor executor(1);
  UidEchoReq held;
  held.userInfo.uid = flat::Uid(1);
  held.hold = true;
  auto blocked = UidEcho<>::echo(ctx, held).scheduleOn(&executor).start().via(&executor);
  SCOPE_EXIT {
    service->release.post();
    if (blocked.valid()) blocked.wait();
  };
  ASSERT_TRUE(service->started.try_wait_for(std::chrono::seconds(10)));

  UidEchoReq probe;
  probe.userInfo.uid = held.userInfo.uid;
  ASSERT_ERROR(folly::coro::blockingWait(UidEcho<>::check(ctx, probe)), RPCCode::kRequestRefused);
  probe.userInfo.uid = flat::Uid(2);
  ASSERT_RESULT_EQ(2, folly::coro::blockingWait(UidEcho<>::check(ctx, probe)));
  EXPECT_TRUE(service->sawDeadline.load());
  EXPECT_FALSE(blocked.isReady());

  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\ncoroutine_ratio = 0.5"}));
  probe.userInfo.uid = held.userInfo.uid;
  UserRequestOptions options;
  options.timeout = 500_ms;
  options.closeTransportOnTimeout = false;
  auto queued = UidEcho<>::check(ctx, probe, &options).scheduleOn(&executor).start().via(&executor);
  SCOPE_EXIT {
    if (queued.valid()) queued.wait();
  };
  auto waitForPending = [&](uint32_t expected) {
    const auto deadline = RelativeTime::now() + 2_s;
    while (pool.keyedPending() != expected && RelativeTime::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pool.keyedPending() == expected;
  };
  ASSERT_TRUE(waitForPending(1));
  auto expired = std::move(queued).get();
  ASSERT_FALSE(expired);
  const auto code = expired.error().code();
  EXPECT_TRUE(code == RPCCode::kRequestExpired || code == RPCCode::kTimeout);
  ASSERT_TRUE(waitForPending(0));
  EXPECT_EQ(service->checks.load(), 1);

  auto disabled = UidEcho<>::check(ctx, probe).scheduleOn(&executor).start().via(&executor);
  SCOPE_EXIT {
    if (disabled.valid()) disabled.wait();
  };
  ASSERT_TRUE(waitForPending(1));
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\ncoroutine_ratio = 0.0"}));
  ASSERT_ERROR(std::move(disabled).get(), StatusCode::kAccessDenied);
  ASSERT_ERROR(folly::coro::blockingWait(UidEcho<>::check(ctx, probe)), StatusCode::kAccessDenied);
  EXPECT_EQ(pool.keyedPending(), 0);

  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\ncoroutine_ratio = 0.25"}));
  ASSERT_ERROR(folly::coro::blockingWait(UidEcho<>::check(ctx, probe)), RPCCode::kRequestRefused);
  EXPECT_EQ(service->checks.load(), 1);

  service->release.post();
  ASSERT_RESULT_EQ(1, std::move(blocked).get());
}

class TestProcessor : public SetupIB {};

TEST_F(TestProcessor, TooManyProcessingRequests) {
  constexpr auto kMaxProcessingRequestsNum = 10;
  constexpr auto kConcurrentRequestsNum = 16;

  Server::Config serverConfig;
  serverConfig.groups(0).processor().set_max_processing_requests_num(kMaxProcessingRequestsNum);
  Server server(serverConfig);
  ASSERT_TRUE(server.setup());
  auto impl = std::make_unique<EchoServiceImpl>();
  auto ptr = impl.get();
  server.addSerdeService(std::move(impl));
  ASSERT_TRUE(server.start());
  ASSERT_EQ(ptr->error(), 0);

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(server.groups().front()->addressList().front());

  folly::coro::blockingWait([&]() -> CoTask<void> {
    Echo<> client;
    std::vector<folly::SemiFuture<Result<EchoRsp>>> requests;
    requests.reserve(kConcurrentRequestsNum);
    EchoReq echoReq{};
    for (auto i = 0; i < kConcurrentRequestsNum; ++i) {
      requests.push_back(client.echo(ctx, echoReq).semi());
    }
    auto results = co_await folly::collectAll(std::move(requests));

    auto succ = 0;
    auto fail = 0;
    for (auto &result : results) {
      auto &rsp = *result;
      if (rsp.hasError()) {
        ++fail;
        CO_ASSERT_EQ(rsp.error().code(), RPCCode::kRequestRefused);
      } else {
        ++succ;
      }
    }

    CO_ASSERT_GE(succ, kMaxProcessingRequestsNum);
    CO_ASSERT_GT(fail, 0);
    CO_ASSERT_LE(fail, kConcurrentRequestsNum - kMaxProcessingRequestsNum);
    CO_ASSERT_NE(ptr->error(), 0);
    CO_ASSERT_EQ(ptr->error(), fail);

    auto [rsp, _] = co_await folly::coro::collectAll(client.echo(ctx, EchoReq{}), [&]() -> CoTask<void> {
      co_await folly::coro::sleep(10ms);
      server.stopAndJoin();
    }());
  }());
}

TEST_F(TestProcessor, PooledRequestsBypassOverload) {
  constexpr auto kMaxProcessingRequestsNum = 10;
  constexpr auto kConcurrentRequestsNum = 128;
  constexpr auto kPooledRequestsNum = 64;

  // Dedicated pool for the hello method: its bounded queue is the only
  // admission control for requests routed to it.
  DynamicCoroutinesPool::Config poolConfig;
  poolConfig.set_coroutines_num(16);
  poolConfig.set_queue_size(kConcurrentRequestsNum);
  poolConfig.set_threads_num(4);
  DynamicCoroutinesPool pool(poolConfig, "TestDedicatedPool");
  ASSERT_TRUE(pool.start());

  Server::Config serverConfig;
  serverConfig.groups(0).processor().set_max_processing_requests_num(kMaxProcessingRequestsNum);
  Server server(serverConfig);
  ASSERT_TRUE(server.setup());
  server.addSerdeService(std::make_unique<EchoServiceImpl>());
  // Route the hello method to the dedicated pool: it should be admitted even
  // when the processing requests count exceeds the limit.
  server.groups().front()->setCoroutinesPoolGetter(
      [&pool](const serde::MessagePacket<> &packet) -> DynamicCoroutinesPool * {
        if (packet.serviceId == Echo<>::kServiceID && packet.methodId == Echo<>::helloMethodId) return &pool;
        return nullptr;
      });
  ASSERT_TRUE(server.start());

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(server.groups().front()->addressList().front());

  folly::coro::blockingWait([&]() -> CoTask<void> {
    Echo<> echoClient;

    // Saturate the processor with slow echo requests.
    EchoReq echoReq{};
    std::vector<folly::SemiFuture<Result<EchoRsp>>> slowRequests;
    slowRequests.reserve(kConcurrentRequestsNum);
    for (auto i = 0; i < kConcurrentRequestsNum; ++i) {
      slowRequests.push_back(echoClient.echo(ctx, echoReq).semi());
    }

    // Give the slow requests a moment to fill up all processing slots.
    co_await folly::coro::sleep(10ms);

    // Pooled requests should succeed even though the processor is saturated.
    HelloReq helloReq{};
    std::vector<folly::SemiFuture<Result<HelloRsp>>> pooledRequests;
    pooledRequests.reserve(kPooledRequestsNum);
    for (auto i = 0; i < kPooledRequestsNum; ++i) {
      pooledRequests.push_back(echoClient.hello(ctx, helloReq).semi());
    }
    auto pooledResults = co_await folly::collectAll(std::move(pooledRequests));
    for (auto &result : pooledResults) {
      CO_ASSERT_TRUE(!result->hasError()) << result->error().describe();
    }

    // Normal requests above the limit are still refused.
    auto slowResults = co_await folly::collectAll(std::move(slowRequests));
    auto succ = 0;
    auto fail = 0;
    for (auto &result : slowResults) {
      auto &rsp = *result;
      if (rsp.hasError()) {
        ++fail;
        CO_ASSERT_EQ(rsp.error().code(), RPCCode::kRequestRefused);
      } else {
        ++succ;
      }
    }
    CO_ASSERT_GE(succ, kMaxProcessingRequestsNum);
    CO_ASSERT_GT(fail, 0);

    server.stopAndJoin();
  }());
  pool.stopAndJoin();
}

TEST_F(TestProcessor, PooledRequestsBoundedByPoolCapacity) {
  constexpr auto kMaxProcessingRequestsNum = 2;
  constexpr auto kPoolCoroutinesNum = 4;
  constexpr auto kPoolQueueSize = 8;
  constexpr auto kPoolCapacity = kPoolCoroutinesNum + kPoolQueueSize;
  constexpr auto kConcurrentRequestsNum = 128;

  DynamicCoroutinesPool::Config poolConfig;
  poolConfig.set_coroutines_num(kPoolCoroutinesNum);
  poolConfig.set_queue_size(kPoolQueueSize);
  poolConfig.set_threads_num(4);
  DynamicCoroutinesPool pool(poolConfig, "TestDedicatedPool");
  ASSERT_TRUE(pool.start());

  Server::Config serverConfig;
  serverConfig.groups(0).processor().set_max_processing_requests_num(kMaxProcessingRequestsNum);
  Server server(serverConfig);
  ASSERT_TRUE(server.setup());
  server.addSerdeService(std::make_unique<EchoServiceImpl>());
  // Route the slow echo method to the dedicated pool: it bypasses the normal
  // limit and is only bounded by the pool's capacity (coroutines + queue).
  server.groups().front()->setCoroutinesPoolGetter(
      [&pool](const serde::MessagePacket<> &packet) -> DynamicCoroutinesPool * {
        if (packet.serviceId == Echo<>::kServiceID && packet.methodId == Echo<>::echoMethodId) return &pool;
        return nullptr;
      });
  ASSERT_TRUE(server.start());

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(server.groups().front()->addressList().front());

  folly::coro::blockingWait([&]() -> CoTask<void> {
    Echo<> echoClient;
    EchoReq echoReq{};
    std::vector<folly::SemiFuture<Result<EchoRsp>>> requests;
    requests.reserve(kConcurrentRequestsNum);
    for (auto i = 0; i < kConcurrentRequestsNum; ++i) {
      requests.push_back(echoClient.echo(ctx, echoReq).semi());
    }
    auto results = co_await folly::collectAll(std::move(requests));

    auto succ = 0;
    auto fail = 0;
    for (auto &result : results) {
      auto &rsp = *result;
      if (rsp.hasError()) {
        ++fail;
        CO_ASSERT_EQ(rsp.error().code(), RPCCode::kRequestRefused);
      } else {
        ++succ;
      }
    }

    // Pooled requests are admitted beyond the normal limit...
    CO_ASSERT_GT(succ, kMaxProcessingRequestsNum);
    // ...but the excess above the pool capacity is refused (with some slack
    // for requests that complete while the burst is still arriving).
    CO_ASSERT_LE(succ, 2 * kPoolCapacity);
    CO_ASSERT_GE(fail, kConcurrentRequestsNum - 2 * kPoolCapacity);

    server.stopAndJoin();
  }());
  pool.stopAndJoin();
}

namespace {

struct ExpiredScenarioCounters {
  uint32_t processed = 0;
  uint32_t sawExpired = 0;
  uint32_t expired = 0;
  uint32_t otherErrors = 0;
};

// Common driver for the expired-request tests: occupy a single-coroutine pool with a slow request,
// then queue several requests whose client-side timeout elapses while they wait in the pool.
// Returns the service counters after the pool drained.
ExpiredScenarioCounters runExpiredRequestsScenario(bool rejectExpiredRequests, int queuedRequestsNum) {
  constexpr auto kSlowRequestMs = 500;

  // Route echo to a single-coroutine pool so that subsequent requests queue behind a slow one.
  DynamicCoroutinesPool::Config poolConfig;
  poolConfig.set_coroutines_num(1);
  poolConfig.set_queue_size(64);
  poolConfig.set_threads_num(1);
  DynamicCoroutinesPool pool(poolConfig, "TestDedicatedPool");
  EXPECT_TRUE(pool.start());

  Server::Config serverConfig;
  serverConfig.groups(0).processor().set_reject_expired_requests(rejectExpiredRequests);
  Server server(serverConfig);
  EXPECT_TRUE(server.setup());
  auto impl = std::make_unique<SleepEchoServiceImpl>();
  auto ptr = impl.get();
  server.addSerdeService(std::move(impl));
  server.groups().front()->setCoroutinesPoolGetter(
      [&pool](const serde::MessagePacket<> &packet) -> DynamicCoroutinesPool * {
        if (packet.serviceId == Echo<>::kServiceID && packet.methodId == Echo<>::echoMethodId) return &pool;
        return nullptr;
      });
  EXPECT_TRUE(server.start());

  Client::Config clientConfig;
  Client client{clientConfig};
  client.start();
  auto ctx = client.serdeCtx(server.groups().front()->addressList().front());

  folly::coro::blockingWait([&]() -> CoTask<void> {
    Echo<> echoClient;

    // The slow request occupies the pool's single coroutine for kSlowRequestMs.
    EchoReq slowReq{};
    slowReq.val = std::to_string(kSlowRequestMs);
    auto [slowResult, _] = co_await folly::coro::collectAll(echoClient.echo(ctx, slowReq), [&]() -> CoTask<void> {
      // Give the slow request a moment to occupy the pool coroutine.
      co_await folly::coro::sleep(100ms);
      CO_ASSERT_EQ(ptr->processed(), 1);

      // These requests wait in the pool for ~(kSlowRequestMs - 100)ms, far beyond their 50ms
      // timeout budget: the client times out locally, and (if enabled) the server refuses
      // them with kRequestExpired instead of processing them.
      UserRequestOptions opts;
      opts.timeout = 50_ms;
      // Force the request to carry a serde::Timestamp (which holds the timeout budget).
      opts.logLongRunningThreshold = 10_s;
      // Keep the shared transport alive: the slow request's response still travels on it.
      opts.closeTransportOnTimeout = false;

      EchoReq fastReq{};
      std::vector<folly::SemiFuture<Result<EchoRsp>>> requests;
      requests.reserve(queuedRequestsNum);
      for (auto i = 0; i < queuedRequestsNum; ++i) {
        requests.push_back(echoClient.echo(ctx, fastReq, &opts).semi());
      }
      auto results = co_await folly::collectAll(std::move(requests));
      for (auto &result : results) {
        // The queue wait exceeds the whole timeout budget, so the client always times out
        // before the server-side refusal arrives.
        CO_ASSERT_TRUE(result->hasError());
        CO_ASSERT_EQ(result->error().code(), RPCCode::kTimeout);
      }
    }());
    CO_ASSERT_TRUE(!slowResult.hasError()) << slowResult.error().describe();

    // Let the pool drain the queued (already expired) requests.
    co_await folly::coro::sleep(200ms);
    server.stopAndJoin();
  }());
  pool.stopAndJoin();

  return ExpiredScenarioCounters{ptr->processed(), ptr->sawExpired(), ptr->expired(), ptr->otherErrors()};
}

}  // namespace

TEST_F(TestProcessor, ExpiredRequestsRefusedBeforeProcessing) {
  constexpr auto kQueuedRequestsNum = 4;
  auto counters = runExpiredRequestsScenario(/*rejectExpiredRequests=*/true, kQueuedRequestsNum);

  // Only the slow request was processed; all queued requests were refused with kRequestExpired
  // right before the method invocation.
  ASSERT_EQ(counters.processed, 1);
  ASSERT_EQ(counters.sawExpired, 0);
  ASSERT_EQ(counters.expired, kQueuedRequestsNum);
  ASSERT_EQ(counters.otherErrors, 0);
}

TEST_F(TestProcessor, ExpiredRequestsProcessedWhenRejectDisabled) {
  constexpr auto kQueuedRequestsNum = 4;
  auto counters = runExpiredRequestsScenario(/*rejectExpiredRequests=*/false, kQueuedRequestsNum);

  // With the switch off, the expired requests are still processed as before, but the business
  // layer can observe the expiry via CallContext::isExpired (the slow request carries no
  // timestamp, so it never reads as expired).
  ASSERT_EQ(counters.processed, 1 + kQueuedRequestsNum);
  ASSERT_EQ(counters.sawExpired, kQueuedRequestsNum);
  ASSERT_EQ(counters.expired, 0);
  ASSERT_EQ(counters.otherErrors, 0);
}

}  // namespace hf3fs::net::test
