#include "common/net/ConnectionProbe.h"

#include <algorithm>
#include <folly/Random.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>

#include "common/monitor/Recorder.h"
#include "common/net/IOWorker.h"
#include "common/serde/ClientContext.h"
#include "common/serde/Echo.h"

namespace hf3fs::net {
namespace {

monitor::OperationRecorder probeRecorder("common.net.connection_probe", std::nullopt, true);
monitor::CountRecorder invalidatedRecorder("common.net.connection_probe.invalidated");

const monitor::TagSet rdmaTags = monitor::instanceTagSet("rdma");

}  // namespace

void ConnectionProbe::start(folly::Executor &executor) {
  if (!future_.valid() && !cancel_.isCancellationRequested()) {
    future_ = co_withCancellation(cancel_.getToken(), run()).scheduleOn(&executor).start();
  }
}

void ConnectionProbe::stopAndJoin() {
  cancel_.requestCancellation();
  if (future_.valid()) {
    future_.wait();
  }
}

CoTask<Void> ConnectionProbe::run() {
  FailureMap failures;
  bool enabled = false;
  auto lastRound = RelativeTime::now();
  double intervalFactor = 1.0;

  while (!cancel_.isCancellationRequested()) {
    Duration delay = 100_ms;
    if (!config_.enabled()) {
      enabled = false;
      failures.clear();
    } else {
      if (!enabled) {
        enabled = true;
        lastRound = RelativeTime::now();
        // Spread the first round across the interval when clients start together.
        intervalFactor = folly::Random::randDouble01();
      }
      auto interval = std::max(config_.interval(), Duration(1_ms));
      auto remaining = lastRound + interval * intervalFactor - RelativeTime::now();
      if (remaining <= Duration::zero()) {
        lastRound = RelativeTime::now();
        auto result = co_await folly::coro::co_awaitTry(probeRound(failures));
        if (result.hasException()) {
          if (cancel_.isCancellationRequested()) {
            break;
          }
          XLOGF_EVERY_MS(ERR, 1000, "Connection probe round failed: {}", result.exception().what());
          failures.clear();
        }
        // Keep rounds non-overlapping, with jitter to avoid synchronized bursts.
        intervalFactor = folly::Random::randDouble(0.9, 1.1);
        continue;
      }
      delay = std::min(delay, remaining);
    }
    // Poll hot-updated settings even while disabled, without a callback that could
    // outlive the client. Unlike a zero-interval BackgroundRunner this can re-enable.
    auto slept = co_await folly::coro::co_awaitTry(folly::coro::sleep(delay));
    if (slept.hasException()) {
      break;
    }
  }
  co_return Void{};
}

CoTask<void> ConnectionProbe::probeRound(FailureMap &failures) {
  auto snapshot = ioWorker_.snapshotOutcomeTransports();
  // Exclude TCP (including RDMA negotiation connections) before creating tasks.
  std::erase_if(snapshot, [](const auto &ref) { return !ref.addr.isRDMA(); });
  std::vector<CoTask<uint32_t>> tasks;
  tasks.reserve(snapshot.size());
  for (const auto &ref : snapshot) {
    auto it = failures.find(ref.transport);
    tasks.push_back(probeOne(ref, it == failures.end() ? 0 : it->second));
  }
  auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), std::max(config_.max_concurrency(), 1u));

  // Only this coroutine accesses the map. Rebuilding also drops state for removed
  // connections; weak ownership keys cannot transfer failures to a reused pointer.
  failures.clear();
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i] != 0) {
      failures.emplace(snapshot[i].transport, results[i]);
    }
  }
}

CoTask<uint32_t> ConnectionProbe::probeOne(ConnectionManager::OutcomeTransportRef ref, uint32_t failures) {
  auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested() || !config_.enabled()) {
    co_return 0;
  }
  auto tr = ioWorker_.acquireOutcomeTransport(ref);
  if (!tr || !tr->isRDMA()) {
    co_return 0;
  }

  // ClientContext only stores tr.get(); keep the strong reference until the RPC
  // completes. Never retry through IOWorker: another connection cannot validate tr.
  serde::ClientContext ctx(tr);
  UserRequestOptions options;
  options.timeout = std::max(config_.timeout(), Duration(1_ms));
  options.sendRetryTimes = 0;
  serde::echo::Message req{};
  auto record = probeRecorder.record(rdmaTags);
  // Waiter owns a reference to an item in the RPC coroutine. Drain the call even
  // during shutdown; stop only prevents further probes and failure-driven closes.
  auto result = co_await co_withCancellation(CancellationToken{}, serde::echo::Service<>::echo(ctx, req, &options));
  auto code = result.hasValue() ? StatusCode::kOK : result.error().code();
  record.reportWithCode(code);

  if (cancellation.isCancellationRequested() || !config_.enabled() || !ioWorker_.acquireOutcomeTransport(ref)) {
    co_return 0;
  }
  if (code != RPCCode::kTimeout && code != RPCCode::kSendFailed) {
    // A refusal/ACL error is still a round trip. Do not clear shared address/NIC
    // health: other transports may have independently reported a path failure.
    co_return 0;
  }

  auto threshold = std::max(config_.failure_threshold(), 1u);
  if (failures >= threshold - 1) {
    XLOGF(WARN, "Connection probe failed {} times, invalidate {}: {}", threshold, tr->describe(), result.error());
    invalidatedRecorder.addSample(1, rdmaTags);
    // Only this transport is removed. Its existing cleanup handles waiter failure
    // and RDMA path repair; no address-wide drop or new probe-driven connect.
    tr->invalidate();
    co_return 0;
  }
  co_return failures + 1;
}

}  // namespace hf3fs::net
