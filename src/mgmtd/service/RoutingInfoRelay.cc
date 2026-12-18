#include "RoutingInfoRelay.h"

#include <fmt/format.h>
#include <folly/CancellationToken.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/coro/Task.h>
#include <folly/experimental/coro/ViaIfAsync.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>

#include "MgmtdConfig.h"
#include "MgmtdState.h"
#include "common/kv/WithTransaction.h"
#include "common/monitor/Recorder.h"
#include "fbs/mgmtd/Rpc.h"
#include "fdb/FDBRetryStrategy.h"

namespace hf3fs::mgmtd {
namespace {
constexpr Duration kLeaseReadTimeout = 100_ms;

// A read of the stored lease takes a few hundred microseconds, but
// the default strategy (10 retries of up to 1s) would let a sick FDB client hold a round for
// seconds; a round only fails without one.
kv::FDBRetryStrategy::Config leaseReadRetryConfig() {
  kv::FDBRetryStrategy::Config config;
  config.maxBackoff = 50_ms;
  config.maxRetryCount = 1;
  config.retryMaybeCommitted = false;
  return config;
}

// 0.5-1s, +-20%: at most about two reads per second per follower (rounds are single-flight), and a
// new primary is followed almost at once. The cache uses the state's clock, so that a node with a
// virtual clock (chaos) does not keep a value far past its TTL; tests set it to 0.
Duration randomLeaseCacheDuration() {
  auto base = Duration(std::chrono::microseconds(folly::Random::rand32(500'000, 1'000'000)));
  return base * (folly::Random::rand32(80, 121) / 100.0);
}

// The whitelist of status codes reported on a failed round: enough to tell a quick refusal from a
// timeout, an ACL denial and a primary that does not know the method, without a high-cardinality
// tag.
std::string_view relayStatusCodeName(status_code_t code) {
  if (code == MgmtdCode::kNotPrimary) return "kNotPrimary";
  if (code == RPCCode::kTimeout) return "kTimeout";
  if (code == RPCCode::kRequestRefused) return "kRequestRefused";
  if (code == StatusCode::kAccessDenied) return "kAccessDenied";
  if (code == RPCCode::kInvalidMethodID) return "kInvalidMethodID";
  return "other";
}
}  // namespace

void RoutingInfoRelay::recordAnswer(std::string_view result) {
  static monitor::CountRecorder answerCount("MgmtdService.RoutingInfoRelayAnswer");
  answerCount.addSample(1, monitor::instanceTagSet(std::string(result)));
}

CoTask<RoutingInfoRelay::Snapshot> RoutingInfoRelay::confirm(MgmtdState &state) {
  // Read on arrival, before waiting for the lock: rounds up to `ticket` were started before this
  // request arrived, so what they confirmed may be older than the request.
  auto ticket = started_.load();
  // Reset at every collection: reports the requests waiting when the latest one of the period arrived.
  static monitor::ValueRecorder waitersGauge("MgmtdService.RoutingInfoRelayWaiters");
  waitersGauge.set(++waiters_);
  auto leave = folly::makeGuard([this] { --waiters_; });
  auto lock = co_await mu_.co_scoped_lock();
  if (done_ > ticket || (acceptEarlierRound_ && last_)) co_return last_;
  auto seq = ++started_;
  last_ = co_await runRound(state);
  done_ = seq;
  co_return last_;
}

CoTask<RoutingInfoRelay::Snapshot> RoutingInfoRelay::runRound(MgmtdState &state) {
  // instance = how the round ended: null, full, disabled, no_lease, fdb_no_lease, fdb_expired,
  // fdb_self, fdb_read_error, rpc_error, invalid_version, not_newer.
  // tag = lease_source=local / lease_source=fdb / lease_source=none: which lease picked the target.
  // status_code (rpc_error only) = kNotPrimary / kTimeout / kRequestRefused / kAccessDenied /
  // kInvalidMethodID / other.
  static monitor::LatencyRecorder roundLatency("MgmtdService.RoutingInfoRelayRound");
  auto begin = SteadyClock::now();
  auto finish =
      [&](std::string_view result, Snapshot snapshot, std::string_view leaseSource, std::string_view statusCode = {}) {
        // The value carries its own name so that the shared `tag` column can be filtered on it.
        auto tags = monitor::instanceTagSet(std::string(result), fmt::format("lease_source={}", leaseSource));
        if (!statusCode.empty()) tags.addTag(monitor::TagKey::kStatusCode, statusCode);
        roundLatency.addSample(SteadyClock::now() - begin, tags);
        return snapshot;
      };

  auto timeout = state.config_.routing_info_relay_upstream_timeout();
  if (timeout == 0_s) co_return finish("disabled", nullptr, "none");
  // The lease only tells whom to ask. A wrong or outdated one cannot produce a wrong answer: the
  // request below is only answered by a mgmtd that passes ensureSelfIsPrimary itself.
  auto now = state.utcNow();
  auto trusted = co_await state.currentLease(now);
  std::optional<flat::MgmtdLeaseInfo> lease;
  std::string_view source = "none";
  if (trusted) {
    lease = std::move(trusted);
    source = "local";
  } else {
    // A lease slot that this node's clock no longer trusts is followed to the store. The stored
    // lease is the newer one whenever the ExtendLease task of this node is behind (it may be
    // stuck): the primary has extended it, or another node has taken it, which by that node's
    // clock happens only after its end but by this node's clock may be earlier. An empty slot
    // (standby, disabled, first round not done) has nothing to follow, and a slot still in time is
    // untrusted only while this node has taken the lease itself and is loading its data. A node
    // switched to standby in the last interval, whose slot still holds a lease, does read and may
    // answer like any follower.
    auto slot = *state.loadLease();
    if (!slot.lease.has_value() || now + state.config_.suspicious_lease_interval().asUs() < slot.lease->leaseEnd) {
      co_return finish("no_lease", nullptr, "none");
    }
    // Test-only: legacy behavior, where a follower whose slot was not trusted never reads the store
    // and every such round fails here. The chaos test enables this for all nodes.
    if (disableFdbReadForTest_) co_return finish("no_lease", nullptr, "none");
    auto stored = co_await readStoredLeaseCached(state);
    if (stored.failed) co_return finish("fdb_read_error", nullptr, "fdb");
    if (!stored.lease) co_return finish("fdb_no_lease", nullptr, "fdb");
    // The same trustworthiness check as currentLease, with this node's clock: the stored lease may
    // be the one in the slot, when nobody has extended or taken it.
    if (now + state.config_.suspicious_lease_interval().asUs() >= stored.lease->leaseEnd) {
      co_return finish("fdb_expired", nullptr, "fdb");
    }
    lease = std::move(stored.lease);
    source = "fdb";
  }
  if (lease->primary.nodeId == state.selfId()) {
    // A stored lease that names this node is one it has committed (an extension, or taking the lease)
    // but not published to the slot yet; a lease of its own that it could not extend is not trusted
    // and has failed above. There is nobody else to ask, and it does not answer from unpublished data.
    co_return finish(source == "fdb" ? "fdb_self" : "no_lease", nullptr, source);
  }
  auto addrs = flat::extractAddresses(lease->primary.serviceGroups, "Mgmtd");
  if (addrs.empty()) co_return finish("no_lease", nullptr, source);

  // Pass all addresses of the primary; the net layer picks a healthy one and fails over.
  auto stub = state.env_->mgmtdStubFactory()->create(net::AddressList::from(addrs));
  auto held = relay_ ? relay_->routingInfoVersion : flat::RoutingInfoVersion(0);
  // getRoutingInfoForRelay: only a primary answers it, so another follower never does; and the primary
  // admits it apart from its clients' getRoutingInfo, so a herd of those does not refuse this round
  // and send every request waiting for it to the primary as well.
  auto rsp =
      co_await stub->getRoutingInfoForRelayWithTimeout(GetRoutingInfoReq::create(state.env_->appInfo().clusterId, held),
                                                       timeout,
                                                       state.config_.close_transport_on_timeout());
  if (rsp.hasError()) {
    XLOGF(WARN, "RoutingInfoRelay: primary {} did not confirm v{}: {}", lease->primary.nodeId, held, rsp.error());
    // The primary is behind relay_: only possible outside the lease and version assumptions. relay_
    // is kept (it never moves back), so this follower keeps refusing until it is restarted.
    if (rsp.error().code() == MgmtdCode::kInvalidRoutingInfoVersion) {
      co_return finish("invalid_version", nullptr, source);
    }
    co_return finish("rpc_error", nullptr, source, relayStatusCodeName(rsp.error().code()));
  }
  if (!rsp->info) {
    // "No change" confirms relay_; without one there is nothing to serve.
    co_return relay_ ? finish("null", relay_, source) : finish("not_newer", nullptr, source);
  }
  if (relay_ && rsp->info->routingInfoVersion <= relay_->routingInfoVersion) {
    XLOGF(ERR,
          "RoutingInfoRelay: primary {} answered v{} to a request holding v{}",
          lease->primary.nodeId,
          rsp->info->routingInfoVersion,
          held);
    co_return finish("not_newer", nullptr, source);
  }
  relay_ = std::move(rsp->info);
  co_return finish("full", relay_, source);
}

CoTask<RoutingInfoRelay::StoredLease> RoutingInfoRelay::readStoredLease(MgmtdState &state) {
  // instance = how the read ended: ok, none, error, timeout (the budget ran out and cancelled it).
  static monitor::LatencyRecorder readLatency("MgmtdService.RoutingInfoRelayFdbRead");
  auto begin = SteadyClock::now();
  auto finish = [&](std::string_view result, StoredLease lease) {
    readLatency.addSample(SteadyClock::now() - begin, monitor::instanceTagSet(std::string(result)));
    return lease;
  };

  auto txn = state.env_->kvEngine()->createReadonlyTransaction();
  if (!txn) co_return finish("error", StoredLease{.failed = true});

  // The transaction is owned here rather than by the helper below, so that the watchdog can cancel
  // it: a helper that owns the transaction (the unique_ptr overload) hides it, and a coroutine
  // timeout only requests cancellation, which an FDB wait does not observe. The read is not
  // committed and takes no writer mutex, so it neither blocks nor loses an extension.
  auto stop = folly::CancellationSource();
  auto read = [&]() -> CoTask<StoredLease> {
    auto res =
        co_await kv::WithTransaction(kv::FDBRetryStrategy(leaseReadRetryConfig()))
            .run(*txn, [&state](kv::IReadOnlyTransaction &readTxn) -> CoTryTask<std::optional<flat::MgmtdLeaseInfo>> {
              co_return co_await state.store_.loadMgmtdLeaseInfo(readTxn);
            });
    if (res.hasError()) co_return StoredLease{.failed = true};
    co_return StoredLease{.lease = std::move(*res)};
  };
  auto watchdog = [&]() -> CoTask<bool> {
    co_await folly::coro::co_withCancellation(stop.getToken(),
                                              folly::coro::sleepReturnEarlyOnCancel(kLeaseReadTimeout));
    if (stop.isCancellationRequested()) co_return false;
    // The read below fails with operation_cancelled whatever cancel() reports; a budget that ran
    // out is what the round reports.
    IGNORE_RESULT(co_await txn->cancel());
    co_return true;
  };

  auto executor = co_await folly::coro::co_current_executor;
  auto readFuture = read().scheduleOn(executor).start().via(executor);
  auto watchdogFuture = watchdog().scheduleOn(executor).start().via(executor);
  // Await both before returning: the transaction must outlive neither coroutine, and the budget
  // must hold for every path.
  auto readResult = co_await folly::coro::co_awaitTry(std::move(readFuture));
  stop.requestCancellation();
  bool timedOut = co_await std::move(watchdogFuture);
  if (readResult.hasException()) co_return finish(timedOut ? "timeout" : "error", StoredLease{.failed = true});
  auto lease = std::move(*readResult);
  if (lease.failed) co_return finish(timedOut ? "timeout" : "error", std::move(lease));
  if (!lease.lease) co_return finish("none", std::move(lease));
  co_return finish("ok", std::move(lease));
}

CoTask<RoutingInfoRelay::StoredLease> RoutingInfoRelay::readStoredLeaseCached(MgmtdState &state) {
  auto now = state.utcNow();
  if (now < leaseValidUntil_) {
    if (leaseReadFailed_) co_return StoredLease{.failed = true};
    co_return StoredLease{.lease = leaseValue_};
  }
  if (now < leaseReadRetryAfter_) co_return StoredLease{.failed = true};

  auto lease = co_await readStoredLease(state);
  Duration ttl;
  Duration minInterval;
  if (leaseCacheTtlForTest_) {
    ttl = *leaseCacheTtlForTest_;
    minInterval = leaseReadMinIntervalForTest_.value_or(ttl);
  } else {
    ttl = randomLeaseCacheDuration();
    minInterval = randomLeaseCacheDuration();
  }
  leaseValidUntil_ = now + ttl;
  // Only a failed read gets the minimum interval. A success is already cached for `ttl`; setting the
  // retry-after on it as well would make a round that arrives after `ttl` but before the
  // independently sampled `minInterval` report fdb_read_error without reading anything -- a
  // fabricated failure that the client would count as a cheap failed leg.
  leaseReadRetryAfter_ = lease.failed ? now + minInterval : UtcTime{};
  leaseReadFailed_ = lease.failed;
  leaseValue_ = lease.lease;
  co_return lease;
}
}  // namespace hf3fs::mgmtd
