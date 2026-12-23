#include "MgmtdClient.h"

#include <csignal>
#include <folly/Overload.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/BoundedQueue.h>
#include <folly/experimental/coro/FutureUtil.h>
#include <folly/experimental/coro/Promise.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <scn/scn.h>
#include <set>

#include "MgmtdClientCooldown.h"
#include "common/app/ApplicationBase.h"
#include "common/logging/FatalEventHandler.h"
#include "common/monitor/Recorder.h"
#include "common/serde/Serde.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/Duration.h"
#include "common/utils/LogCommands.h"
#include "core/utils/ServiceOperation.h"
#include "core/utils/runOp.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::client {
namespace detail {
MgmtdClientHeartbeatMonitor::MgmtdClientHeartbeatMonitor()
    : lastSuccess_(RelativeTime::now()) {}

void MgmtdClientHeartbeatMonitor::reset(RelativeTime now) {
  auto lock = std::lock_guard(mutex_);
  lastSuccess_ = now;
  failureReported_ = false;
  failureHandled_ = false;
  ++generation_;
}

void MgmtdClientHeartbeatMonitor::setCallback(Callback callback) {
  auto lock = std::lock_guard(mutex_);
  callback_ = callback ? std::make_shared<Callback>(std::move(callback)) : nullptr;
}

MgmtdClientHeartbeatMonitor::CheckResult MgmtdClientHeartbeatMonitor::check(RelativeTime now, Duration threshold) {
  std::shared_ptr<Callback> callback;
  uint64_t generation = 0;
  CheckResult result;
  {
    auto lock = std::lock_guard(mutex_);
    result.elapsed = now - lastSuccess_;
    result.overdue = threshold != Duration::zero() && result.elapsed >= threshold;
    result.firstFailure = result.overdue && !failureReported_;
    result.failureHandled = result.overdue && failureHandled_;
    if (result.firstFailure) {
      failureReported_ = true;
      callback = callback_;
      generation = generation_;
    }
  }

  if (callback) {
    try {
      (*callback)(result.elapsed, threshold);
      result.failureHandled = true;
      auto lock = std::lock_guard(mutex_);
      if (generation_ == generation) {
        failureHandled_ = true;
      }
    } catch (const std::exception &error) {
      XLOGF(ERR, "MgmtdClient: heartbeat failure callback threw an exception: {}", error.what());
    } catch (...) {
      XLOGF(ERR, "MgmtdClient: heartbeat failure callback threw an unknown exception");
    }
  }
  return result;
}
}  // namespace detail

namespace {
using namespace std::chrono_literals;

status_code_t kSkipThisNode = 65535;

using MgmtdStub = MgmtdClient::MgmtdStub;
using MgmtdStubFactory = MgmtdClient::MgmtdStubFactory;
using Impl = MgmtdClient::Impl;
using Callable = std::function<CoTask<void>(Impl &)>;

// Authorization creates private stubs outside the shared actor. Serialize only
// factory construction so existing factories need not support concurrent create().
class SerializedMgmtdStubFactory : public MgmtdStubFactory {
 public:
  explicit SerializedMgmtdStubFactory(std::unique_ptr<MgmtdStubFactory> factory)
      : factory_(std::move(factory)) {}

  std::unique_ptr<MgmtdStub> create(net::AddressList addrs) override {
    std::lock_guard lock(mutex_);
    return factory_->create(std::move(addrs));
  }

 private:
  std::unique_ptr<MgmtdStubFactory> factory_;
  std::mutex mutex_;
};

bool isNetworkError(status_code_t code) { return StatusCode::typeOf(code) == StatusCodeType::RPC; }

bool retryStorageAdminValidation(status_code_t code) {
  switch (code) {
    case RPCCode::kTimeout:
    case RPCCode::kConnectTimeout:
    case RPCCode::kConnectFailed:
    case RPCCode::kConnectRetryable:
    case RPCCode::kSendFailed:
    case RPCCode::kSocketError:
    case RPCCode::kSocketClosed:
    case RPCCode::kRDMAPostFailed:
    case RPCCode::kRDMAError:
    case RPCCode::kRequestRefused:
    case RPCCode::kRequestExpired:
      return true;
    default:
      return false;
  }
}

// Mgmtd endpoints advertised under the "Mgmtd" service, filtered to the configured network type.
// Shared by the actor's connection map and by out-of-actor callers (storage-admin validation), so
// both always agree on where an mgmtd can be reached.
std::vector<net::Address> mgmtdAddresses(const std::vector<flat::ServiceGroupInfo> &serviceGroups,
                                         const MgmtdClient::Config &config) {
  return flat::extractAddresses(serviceGroups, "Mgmtd", config.network_type());
}

// Ordered, deduplicated candidate groups for out-of-actor mgmtd RPCs: the current primary mgmtd
// (per routing status) first, then the other mgmtd nodes, then the configured bootstrap addresses.
// The actor probes via its connection map instead, but both sides use mgmtdAddresses() above and
// the same config filtering here, so a new address source only needs to be added in one place.
std::vector<std::vector<net::Address>> mgmtdCandidates(const MgmtdClient::Config &config,
                                                       const flat::RoutingInfo *routing) {
  std::vector<std::vector<net::Address>> candidates;
  std::set<net::Address> seen;
  auto addCandidate = [&](std::vector<net::Address> addresses) {
    std::vector<net::Address> fresh;
    for (auto address : addresses) {
      if (address == net::Address(0)) continue;
      if (config.network_type() && address.type != *config.network_type()) continue;
      if (seen.insert(address).second) fresh.push_back(address);
    }
    if (!fresh.empty()) candidates.push_back(std::move(fresh));
  };
  if (routing != nullptr) {
    for (bool primary : {true, false}) {
      for (const auto &[id, node] : routing->nodes) {
        if (node.type == flat::NodeType::MGMTD && (node.status == flat::NodeStatus::PRIMARY_MGMTD) == primary) {
          addCandidate(mgmtdAddresses(node.app.serviceGroups, config));
        }
      }
    }
  }
  for (auto address : config.mgmtd_server_addresses()) addCandidate({address});
  return candidates;
}

template <typename T, typename Value>
struct WorkItemBase {
  std::optional<folly::coro::Promise<Result<Value>>> promise;

  static auto makeItemWithWaiter(auto &&...args) {
    T item(std::forward<decltype(args)>(args)...);
    auto [promise, future] = folly::coro::makePromiseContract<Result<Value>>();
    item.promise = std::move(promise);
    return std::make_pair(std::move(item), folly::coro::toTask(std::move(future)));
  }

  static auto makeItem(auto &&...args) { return T(std::forward<decltype(args)>(args)...); }
};

struct ExitWorkItem : WorkItemBase<ExitWorkItem, Void> {};

struct RefreshWorkItem : WorkItemBase<RefreshWorkItem, Void> {
  bool force = false;
  String reason;
  bool viaFollower = false;

  RefreshWorkItem(bool f, std::string_view r, bool v)
      : force(f),
        reason(r),
        viaFollower(v) {}
};

struct HeartbeatWorkItem : WorkItemBase<HeartbeatWorkItem, mgmtd::HeartbeatRsp> {};

struct CallableWorkItem : WorkItemBase<CallableWorkItem, Void> {
  std::string_view methodName;
  Callable callable;

  CallableWorkItem(std::string_view name, Callable c)
      : methodName(name),
        callable(std::move(c)) {}
};

struct WorkItem {
  std::variant<ExitWorkItem, RefreshWorkItem, HeartbeatWorkItem, CallableWorkItem> variant;

  template <typename WI>
  static auto makeItemWithWaiter(auto &&...args) {
    auto [wi, waitItem] = WI::makeItemWithWaiter(std::forward<decltype(args)>(args)...);
    auto item = std::make_unique<WorkItem>();
    item->variant = std::move(wi);
    return std::make_pair(std::move(item), std::move(waitItem));
  }

  template <typename WI>
  static auto makeItem(auto &&...args) {
    auto wi = WI::makeItem(std::forward<decltype(args)>(args)...);
    auto item = std::make_unique<WorkItem>();
    item->variant = std::move(wi);
    return std::move(item);
  }
};

struct Conn {
  flat::NodeId nodeId{0};
  std::vector<net::Address> addrs;

  net::Address addr() const {
    assert(addrIdx_ < addrs.size());
    return addrs[addrIdx_];
  }

  MgmtdStub &stub(MgmtdStubFactory &factory) {
    if (!stub_) {
      stub_ = factory.create(addr());
    }
    return *stub_;
  }

  void switchAddr() {
    stub_.reset();
    addrIdx_ = (addrIdx_ + 1) % addrs.size();
  }

 private:
  size_t addrIdx_{0};
  std::unique_ptr<MgmtdStub> stub_;
};

}  // namespace

struct MgmtdClient::Impl {
  struct ProbeContext {
    robin_hood::unordered_set<net::Address> probedAddrs;

    bool probed(net::Address addr) const { return probedAddrs.contains(addr); }
  };

  // How an attempt to refresh from a follower ended. Skipped* means no follower was asked at all.
  enum class RelayAttempt { SkippedDisabled, SkippedCooldown, SkippedNoCandidate, SkippedNoSnapshot, Failed, Accepted };

  // What refreshViaFollower() reports to refreshRoutingInfoImpl(), which decides the cooldown: the
  // final value depends on whether the fallback to the primary also failed, and on whether the world
  // changed while it ran.
  struct RelayOutcome {
    RelayAttempt kind = RelayAttempt::SkippedDisabled;
    Duration took{};            // how long the attempt took (only for latency; not the cooldown)
    Duration cooldownCost{};    // what the failure costs when the world is not broken
    SteadyTime legEnd{};        // when the attempt ended; the cooldown is anchored here
    std::string_view result{};  // the result instance: error / timeout / not_newer
  };

  // The believed primary is written only here. The world moved on when the primary is another node
  // than the last one known, and then a cooldown taken in the old world (a black hole, a doomed
  // follower) no longer applies. Setting it to 0 (give up, probe again) is not a change of world,
  // and neither is finding the same primary again afterwards: both keep the cooldown.
  void setPrimaryMgmtdId(flat::NodeId id) {
    primaryMgmtdId_ = id;
    if (id == flat::NodeId(0) || id == knownPrimaryMgmtdId_) return;
    knownPrimaryMgmtdId_ = id;
    ++primaryGeneration_;
    relayRetryAfter_ = SteadyTime{};
    static monitor::CountRecorder resetCount("MgmtdClient.RoutingInfoRelayCooldownReset");
    resetCount.addSample(1, monitor::instanceTagSet("primary_changed"));
  }

  CoTryTask<void> retryOnError(ProbeContext &probeContext, Conn &conn, Status &error) {
    auto switchRes = co_await trySwitchProbeTarget(probeContext, conn, error);
    if (switchRes.hasError() && switchRes.error().code() != kSkipThisNode) CO_RETURN_ERROR(switchRes);
    if (!switchRes.hasError()) {
      if (*switchRes == conn.nodeId) co_return Void{};
      setPrimaryMgmtdId(*switchRes);
    }
    auto primaryRes = co_await probePrimary(probeContext);
    if (!primaryRes.hasError() && primaryRes->has_value()) {
      setPrimaryMgmtdId(primaryRes->value());
      co_return Void{};
    }
    setPrimaryMgmtdId(flat::NodeId(0));  // force fresh probe next time
    co_return makeError(MgmtdClientCode::kPrimaryMgmtdNotFound);
  }

  CoTryTask<flat::NodeId> trySwitchProbeTarget(ProbeContext &probeContext, Conn &conn, Status &error) {
    auto code = error.code();
    if (isNetworkError(code) || code == MgmtdCode::kNotPrimary) {
      if (code == MgmtdCode::kNotPrimary) {
        XLOGF(INFO, "MgmtdClient: mark node as NotPrimary {} {}", conn.nodeId, serde::toJsonString(conn.addrs));
        probeContext.probedAddrs.insert(conn.addrs.begin(), conn.addrs.end());

        uint32_t id = 0;
        auto result = scn::scan(String(error.message()), "{}", id);
        if (result) {
          if (mgmtds_.contains(flat::NodeId(id))) {
            XLOGF(INFO, "MgmtdClient: found potential primary: {}", flat::NodeId(id));
            co_return flat::NodeId(id);
          } else {
            XLOGF(WARN, "MgmtdClient: found unknown potential primary: {}", flat::NodeId(id));
          }
        }
        co_return makeError(kSkipThisNode);
      } else {
        probeContext.probedAddrs.insert(conn.addr());
        conn.switchAddr();
        if (!probeContext.probed(conn.addr())) {
          co_return conn.nodeId;
        }
        XLOGF(INFO, "MgmtdClient: mark node as Skipped {} {}", conn.nodeId, serde::toJsonString(conn.addrs));
        probeContext.probedAddrs.insert(conn.addrs.begin(), conn.addrs.end());
        co_return makeError(kSkipThisNode);
      }
    }
    co_return makeError(std::move(error));
  }

  template <typename F>
  auto withRetry(std::string_view methodName, F &&f) -> std::invoke_result_t<F, MgmtdStub &> {
    ProbeContext probeContext;
    if (primaryMgmtdId_ == 0) CO_RETURN_ON_ERROR(co_await connect(probeContext));

    for (bool retried = false;;) {
      auto &conn = getMgmtdConn(primaryMgmtdId_);
      auto &stub = conn.stub(*mgmtdStubFactory_);
      if (retried)
        XLOGF(INFO, "MgmtdClient: retry {} via {} {}", methodName, conn.nodeId, conn.addr());
      else
        XLOGF(DBG3, "MgmtdClient: execute {} via {} {}", methodName, conn.nodeId, conn.addr());
      auto res = co_await f(stub);
      LOG_RESULT(DBG, res, "MgmtdClient: {}", methodName);
      if (!res.hasError() || retried) {
        if (retried && res.hasError() && isNetworkError(res.error().code())) {
          setPrimaryMgmtdId(flat::NodeId(0));  // force fresh probe next time
        }
        co_return res;
      }

      CO_RETURN_ON_ERROR(co_await retryOnError(probeContext, conn, res.error()));
      retried = true;
    }
  }

  Impl(String clusterId, std::unique_ptr<MgmtdStubFactory> stubFactory, const Config &config)
      : clusterId_(std::move(clusterId)),
        mgmtdStubFactory_(std::make_unique<SerializedMgmtdStubFactory>(std::move(stubFactory))),
        config_(config),
        workItems_(config_.work_queue_size()) {
    assert(StatusCode::typeOf(kSkipThisNode) == StatusCodeType::Invalid);
  }

  ~Impl() { folly::coro::blockingWait(stop()); }

  template <typename Op>
  auto invoke(Op &op) -> CoTryTask<typename Op::ResType> {
    auto handler = [&](Impl &impl) -> CoTryTask<typename Op::ResType> { CO_INVOKE_OP_DBG(op, "", impl); };
    Result<typename Op::ResType> res = makeError(StatusCode::kUnknown);
    auto callable = [&](Impl &impl) -> CoTask<void> { res = co_await handler(impl); };
    CO_RETURN_ON_ERROR(co_await pushCallable(op.methodName(), std::move(callable)));
    co_return res;
  }

  CoTryTask<void> pushCallable(std::string_view methodName, Callable callable) {
    auto [item, waitItem] = WorkItem::makeItemWithWaiter<CallableWorkItem>(methodName, std::move(callable));
    CO_RETURN_ON_ERROR(tryEnqueue(std::move(item)));
    co_return co_await std::move(waitItem);
  }

  CoTask<void> start(folly::Executor *backgroundExecutor, bool startBackground) {
    auto lock = std::unique_lock(backgroundRunningMu);
    if (backgroundRunning == false) {
      if (!backgroundExecutor) backgroundExecutor = co_await folly::coro::co_current_executor;
      backgroundExecutor_ = backgroundExecutor;
      actor().scheduleOn(backgroundExecutor).start();
      stopping_ = false;
      XLOGF(INFO, "MgmtdClient: started");
    }

    if (startBackground && !backgroundRunner_) {
      startBackgroundTasksWithLock();
    }

    backgroundRunning = true;
  }

  CoTask<void> startBackgroundTasks() {
    auto lock = std::unique_lock(backgroundRunningMu);
    if (backgroundRunning == true && !backgroundRunner_) {
      startBackgroundTasksWithLock();
    }
    co_return;
  }

  void startBackgroundTasksWithLock() {
    assert(!backgroundRunner_);
    backgroundRunner_ = std::make_unique<BackgroundRunner>(backgroundExecutor_);

    auto makeJitteredGetter = [this](auto baseGetter) -> BackgroundRunner::IntervalGetter {
      return [this, baseGetter]() -> Duration {
        auto base = baseGetter();
        auto ratio = config_.interval_jitter_ratio();
        if (ratio <= 0.0 || base <= Duration::zero()) return base;
        auto jitterNs = static_cast<uint64_t>(static_cast<double>(base.count()) * ratio);
        if (jitterNs == 0) return base;
        return base + Duration(std::chrono::nanoseconds(folly::Random::rand64(jitterNs)));
      };
    };

    if (config_.enable_auto_refresh()) {
      auto backoffGetter = [this]() -> Duration {
        auto base = config_.auto_refresh_interval();
        auto maxInterval = config_.auto_refresh_backoff_max_interval();
        auto failures = autoRefreshFailures_.load(std::memory_order_relaxed);
        if (failures == 0 || maxInterval <= base) return base;
        auto interval = base;
        for (uint32_t i = 0; i < std::min(failures, 32u) && interval < maxInterval; ++i) {
          interval = interval * 2;
        }
        return std::min(interval, maxInterval);
      };
      backgroundRunner_->start(
          "AutoRefresh",
          [this] { return autoRefresh(); },
          makeJitteredGetter(std::move(backoffGetter)));
    }
    if (config_.enable_auto_heartbeat()) {
      backgroundRunner_->start(
          "AutoHeartbeat",
          [this] { return autoHeartbeat(); },
          config_.auto_heartbeat_interval_getter());
    }
    if (config_.enable_auto_extend_client_session()) {
      backgroundRunner_->start(
          "AutoExtendClientSession",
          [this] { return autoExtendClientSession(); },
          makeJitteredGetter(config_.auto_extend_client_session_interval_getter()));
    }

    heartbeatMonitor_.reset(RelativeTime::now());
    backgroundRunner_->start(
        "CheckHeartbeatFreeInterval",
        [this] { return checkHeartbeatFreeInterval(); },
        [] { return 1_s; });
  }

  CoTask<void> stop() {
    auto refreshTask = folly::SemiFuture<Result<Void>>::makeEmpty();
    std::shared_ptr<folly::coro::Baton> authDrained;
    {
      auto refreshLock = std::unique_lock(asyncRefreshMu_);
      auto lock = std::unique_lock(backgroundRunningMu);
      if (!backgroundRunning || stopping_) co_return;
      {
        auto authLock = std::lock_guard(authMu_);
        stopping_ = true;
        authDrained = authDrained_;
      }
      refreshTask = std::move(asyncRefreshTask_);
    }
    // Private authorization stubs still reference the underlying network client.
    // Drain them before stop permits the owner to destroy that client.
    if (authDrained) {
      co_await folly::coro::co_withCancellation(CancellationToken{}, *authDrained);
    }
    // Keep the queue open: the async refresh may still need to enqueue work.
    if (refreshTask.valid()) {
      co_await folly::coro::co_awaitTry(std::move(refreshTask));
    }
    {
      auto lock = std::unique_lock(backgroundRunningMu);
      if (backgroundRunning == false) co_return;
      backgroundRunning = false;
    }
    auto [item, waitItem] = WorkItem::makeItemWithWaiter<ExitWorkItem>();
    co_await workItems_.enqueue(std::move(item));
    XLOGF(INFO, "MgmtdClient: wait for stop");
    co_await std::move(waitItem);
    if (backgroundRunner_) {
      co_await backgroundRunner_->stopAll();
      backgroundRunner_.reset();
    }
    XLOGF(INFO, "MgmtdClient: stopped");
  }

  CoTask<void> autoRefresh() {
    if (!config_.enable_auto_refresh()) {
      XLOGF(INFO, "MgmtdClient: AutoRefresh is disabled, skip");
      co_return;
    }
    auto res = co_await autoRefreshRoutingInfo();
    LOG_RESULT(DBG, res, "MgmtdClient: AutoRefresh");

    if (res.hasError() && res.error().code() == MgmtdClientCode::kExit) {
      co_return;
    }

    if (res.hasError()) {
      auto failures = autoRefreshFailures_.fetch_add(1, std::memory_order_relaxed) + 1;
      XLOGF(WARN, "MgmtdClient: AutoRefresh failed {} time(s) in a row: {}", failures, res.error());
    } else {
      autoRefreshFailures_.store(0, std::memory_order_relaxed);
    }
  }

  CoTask<void> autoHeartbeat() {
    if (!config_.enable_auto_heartbeat()) {
      XLOGF(INFO, "MgmtdClient: AutoHeartbeat is disabled, skip");
      co_return;
    }
    auto res = co_await heartbeat();
    LOG_RESULT(DBG, res, "MgmtdClient: AutoHeartbeat");

    if (res.hasError() && res.error().code() == MgmtdClientCode::kExit) {
      co_return;
    }
  }

  CoTask<void> autoExtendClientSession() {
    if (!config_.enable_auto_extend_client_session()) {
      XLOGF(INFO, "MgmtdClient: AutoExtendClientSession is disabled, skip");
      co_return;
    }
    ExtendClientSessionOp op;
    auto res = co_await invoke(op);
    LOG_RESULT(DBG, res, "MgmtdClient: AutoExtendClientSession");

    if (res.hasError() && res.error().code() == MgmtdClientCode::kExit) {
      co_return;
    }
  }

  CoTask<void> checkHeartbeatFreeInterval() {
    auto interval = config_.longest_heartbeat_free_interval();
    if (interval == 0_s) {
      XLOGF(DBG, "MgmtdClient: CheckHeartbeatFreeInterval is disabled, skip");
      co_return;
    }

    auto result = heartbeatMonitor_.check(RelativeTime::now(), interval);
    if (result.overdue) {
      logging::ScopedFatalEventSuppression suppressFatalEvent(result.failureHandled);
      XLOGF(DFATAL,
            "MgmtdClient: the time since the last successful heartbeat is too long {}, suicide",
            result.elapsed);
      ApplicationBase::handleSignal(SIGUSR2);
    }
  }

  struct ExtendClientSessionOp : core::ServiceOperationWithMetric<"MgmtdClient", "ExtendClientSession", "op"> {
    using ResType = Void;

    std::string_view methodName() const { return "ExtendClientSession"; }
    String toStringImpl() const final { return "ExtendClientSession"; }

    CoTryTask<Void> handle(Impl &impl) {
      auto payload = impl.clientSessionPayload_.load(std::memory_order_acquire);
      if (!payload) {
        XLOGF(ERR, "MgmtdClient: ClientSessionPayload not set, can't extend ClientSession");
        co_return makeError(StatusCode::kInvalidArg, "ClientSessionPayload not set");
      }
      if (!impl.clientSessionReq_ || impl.clientSessionReq_->clientId != payload->clientId ||
          impl.clientSessionReq_->data != payload->data) {
        auto req = std::make_unique<mgmtd::ExtendClientSessionReq>();
        req->clusterId = impl.clusterId_;
        req->clientId = payload->clientId;
        req->data = payload->data;
        req->type = payload->nodeType;
        req->user = payload->userInfo;
        req->clientStart = impl.startTime_;
        impl.clientSessionReq_ = std::move(req);
      }
      impl.configStatusGetter_.withRLock([&](auto &func) { impl.clientSessionReq_->configStatus = func(); });

      auto res = co_await impl.withRetry("ExtendClientSession",
                                         [&](MgmtdStub &stub) -> CoTryTask<mgmtd::ExtendClientSessionRsp> {
                                           co_return co_await stub.extendClientSession(
                                               *impl.clientSessionReq_,
                                               impl.config_.close_transport_on_timeout());
                                         });

      if (res.hasError()) {
        if (res.error().code() == MgmtdCode::kClientSessionVersionStale) {
          uint32_t v = 0;
          auto result = scn::scan(String(res.error().message()), "{}", v);
          if (result) {
            impl.clientSessionReq_->clientSessionVersion = flat::ClientSessionVersion(v + 1);
          } else {
            ++impl.clientSessionReq_->clientSessionVersion;
          }
        }
        CO_RETURN_ERROR(res);
      } else {
        ++impl.clientSessionReq_->clientSessionVersion;

        if (res->config) {
          auto configListener = impl.clientConfigListener_.load(std::memory_order_acquire);
          if (!configListener || (*configListener)(res->config->content, res->config->genUpdateDesc())) {
            if (!configListener) {
              XLOGF(WARN, "MgmtdClient: discard new config since no listener found");
            }
            impl.clientSessionReq_->configVersion = res->config->configVersion;
          }
        }
      }
      co_return Void{};
    }
  };

  CoTask<void> actor() {
    auto handler = folly::overload(
        [&](ExitWorkItem &item) -> CoTask<bool> {
          XLOGF(INFO, "MgmtdClient: receive ExitItem");
          if (item.promise) {
            item.promise->setValue(Void{});
          }
          co_return true;
        },
        [&](RefreshWorkItem &item) -> CoTask<bool> {
          XLOGF(DBG, "MgmtdClient: receive RefreshItem force={} reason={}", item.force, item.reason);
          RefreshOp op(item.force, item.reason, item.viaFollower);
          auto res = co_await [&]() -> CoTryTask<void> { CO_INVOKE_OP_DBG(op, "", *this); }();
          if (item.promise) {
            item.promise->setValue(std::move(res));
          }
          co_return false;
        },
        [&](HeartbeatWorkItem &item) -> CoTask<bool> {
          XLOGF(DBG, "MgmtdClient: receive HeartbeatItem");
          HeartbeatOp op;
          auto res = co_await [&]() -> CoTryTask<mgmtd::HeartbeatRsp> { CO_INVOKE_OP_DBG(op, "", *this); }();
          if (res.hasValue()) {
            heartbeatMonitor_.reset(RelativeTime::now());
          }
          if (item.promise) {
            item.promise->setValue(std::move(res));
          }
          co_return false;
        },
        [&](CallableWorkItem &item) -> CoTask<bool> {
          XLOGF(DBG, "MgmtdClient: receive CallableWorkItem {}", item.methodName);
          co_await item.callable(*this);
          if (item.promise) {
            item.promise->setValue(Void{});
          }
          co_return false;
        });
    for (;;) {
      auto item = co_await workItems_.dequeue();
      auto exitTag = co_await folly::coro::co_awaitTry(std::visit(handler, item->variant));
      if (exitTag.hasException()) {
        // Fail this item instead of ending the actor: an ended actor breaks the waiter's promise and leaves later
        // work items, including the ExitWorkItem that stop() waits for, unhandled. This includes OperationCancelled:
        // the actor itself has no cancellation token, so it can only come from the item.
        auto msg = exitTag.exception().what().toStdString();
        std::visit(
            [&](auto &wi) {
              if (wi.promise) {
                wi.promise->setValue(makeError(StatusCode::kUnknown, msg));
              }
            },
            item->variant);
        XLOGF(ERR, "MgmtdClient: work item failed with exception: {}", msg);
        // stop() has its answer now and will not send another ExitWorkItem.
        if (std::holds_alternative<ExitWorkItem>(item->variant)) {
          break;
        }
        continue;
      }
      if (*exitTag) {
        break;
      }
    }
  }

  CoTryTask<void> connect(ProbeContext &probeContext) {
    CO_RETURN_ON_ERROR(initMgmtds());
    XLOGF(INFO, "MgmtdClient: start probe for connecting ...");
    auto primaryRes = co_await probePrimary(probeContext);
    if (!primaryRes.hasError() && primaryRes->has_value()) {
      setPrimaryMgmtdId(primaryRes->value());
      XLOGF(INFO, "MgmtdClient: found new primary {}", primaryMgmtdId_);
      co_return Void{};
    } else {
      if (primaryRes.hasError()) {
        XLOGF(ERR, "MgmtdClient: probePrimary failed: {}", primaryRes.error());
      } else {
        XLOGF(WARN, "MgmtdClient: primary not found");
      }
      co_return makeError(MgmtdClientCode::kPrimaryMgmtdNotFound);
    }
  }

  std::shared_ptr<RoutingInfo> getRoutingInfo() { return routingInfo_.load(std::memory_order_acquire); }

  Result<Void> tryEnqueue(std::unique_ptr<WorkItem> item) {
    auto lock = std::unique_lock(backgroundRunningMu);
    if (!backgroundRunning) {
      return makeError(MgmtdClientCode::kExit);
    }
    if (!workItems_.try_enqueue(std::move(item))) {
      return makeError(MgmtdClientCode::kWorkQueueFull);
    }
    return Void{};
  }

  CoTryTask<void> enqueueAndWaitRefresh(bool force, String reason, bool viaFollower = false) {
    auto [item, waitItem] = WorkItem::makeItemWithWaiter<RefreshWorkItem>(force, reason, viaFollower);
    CO_RETURN_ON_ERROR(tryEnqueue(std::move(item)));
    co_return co_await std::move(waitItem);
  }

  // The periodic refresh: the only one that may be answered by a follower mgmtd. Error-driven
  // refreshes need the new version first and forced ones the primary's own snapshot, so both keep
  // asking the primary directly.
  CoTryTask<void> autoRefreshRoutingInfo() {
    co_return co_await enqueueAndWaitRefresh(/*force=*/false, "auto_refresh", /*viaFollower=*/true);
  }

  CoTryTask<void> refreshRoutingInfo(bool force, std::string_view reason, bool async = false) {
    if (async) co_return triggerRoutingInfoRefresh(force, reason);
    co_return co_await enqueueAndWaitRefresh(force, String(reason));
  }

  Result<Void> triggerRoutingInfoRefresh(bool force, std::string_view reason) {
    auto refreshLock = std::unique_lock(asyncRefreshMu_, std::try_to_lock);
    if (!refreshLock.owns_lock()) return Void{};
    if (stopping_) return makeError(MgmtdClientCode::kExit);
    if (asyncRefreshTask_.valid() && !asyncRefreshTask_.isReady()) return Void{};
    asyncRefreshTask_ = enqueueAndWaitRefresh(force, String(reason)).scheduleOn(backgroundExecutor_).start();
    return Void{};
  }

  Result<Void> initMgmtds() {
    const auto &serverAddrs = config_.mgmtd_server_addresses();
    if (serverAddrs.empty()) {
      return makeError(StatusCode::kInvalidConfig, "Empty mgmtdServers");
    }
    for (auto addr : serverAddrs) {
      if (addr == net::Address(0))
        return makeError(StatusCode::kInvalidConfig, "Invalid MGMTD address: " + addr.toString());
      if (config_.network_type() && addr.type != *config_.network_type()) {
        return makeError(StatusCode::kInvalidConfig,
                         fmt::format("Invalid MGMTD address type: {}. expected {}",
                                     addr.toString(),
                                     magic_enum::enum_name(*config_.network_type())));
      }
      addrMap_.try_emplace(addr, flat::NodeId(0));  // 0 denotes "UNKNOWN"
    }
    return Void{};
  }

  // probe primary in DFS from `[id, conn]`
  // NOTE: callers must handle kSkipThisNode.
  CoTryTask<std::optional<flat::NodeId>> probePrimary(ProbeContext &probeContext,
                                                      Conn &conn,
                                                      int probeChainLength = 0) {
    // TODO: avoid hard code
    if (probeChainLength > 3) {
      XLOGF(ERR, "MgmtdClient: probePrimary stopped due to too long probeChain({})", probeChainLength);
      co_return makeError(kSkipThisNode);
    }

    Result<mgmtd::GetPrimaryMgmtdRsp> primaryRes = mgmtd::GetPrimaryMgmtdRsp::create(std::nullopt);
    auto req = mgmtd::GetPrimaryMgmtdReq::create(clusterId_);
    for (;;) {
      if (probeContext.probed(conn.addr())) {
        conn.switchAddr();
        if (probeContext.probed(conn.addr())) {
          XLOGF(WARN,
                "MgmtdClient: probePrimary mark node as Skipped {} {}",
                conn.nodeId,
                serde::toJsonString(conn.addrs));
          probeContext.probedAddrs.insert(conn.addrs.begin(), conn.addrs.end());
          co_return makeError(kSkipThisNode);
        }
      }

      XLOGF(INFO, "MgmtdClient: probePrimary {} via {} ...", conn.nodeId, conn.addr());
      auto &stub = conn.stub(*mgmtdStubFactory_);
      primaryRes = co_await stub.getPrimaryMgmtd(req, config_.close_transport_on_timeout());
      if (!primaryRes.hasError()) break;

      XLOGF(ERR, "MgmtdClient: probePrimary {} failed: {}", conn.nodeId, primaryRes.error());
      auto switchRes = co_await trySwitchProbeTarget(probeContext, conn, primaryRes.error());
      CO_RETURN_ON_ERROR(switchRes);
      if (*switchRes == conn.nodeId) continue;
      co_return co_await probePrimary(probeContext, getMgmtdConn(*switchRes), probeChainLength + 1);
    }

    if (!primaryRes->primary.has_value()) {
      XLOGF(WARN, "MgmtdClient: probePrimary {} stopped due to no primary", conn.nodeId);
      co_return std::nullopt;
    }

    const auto &primary = *primaryRes->primary;

    if (!tryAddMgmtd(primary.nodeId, primary.serviceGroups)) {
      XLOGF(WARN,
            "MgmtdClient: probePrimary {} stopped due to unexpected node info: {}",
            conn.nodeId,
            serde::toJsonString(primary));
      co_return std::nullopt;
    }

    if (addrMap_[conn.addr()] == primary.nodeId) {
      XLOGF(INFO, "MgmtdClient: probePrimary succeeded at {}", primary.nodeId);
      co_return primary.nodeId;
    }

    co_return co_await probePrimary(probeContext, getMgmtdConn(primary.nodeId), probeChainLength + 1);
  }

  CoTryTask<std::optional<flat::NodeId>> probeUnknownAddrs(ProbeContext &probeContext) {
    for (auto [addr, nodeId] : addrMap_) {
      if (nodeId == flat::NodeId(0)) {  // only probe unknown addrs
        XLOGF(INFO, "MgmtdClient: start probe from unknown address {}", addr);
        auto res = co_await probePrimary(addr);
        if (res.hasError()) {
          if (res.error().code() != kSkipThisNode) co_return res;
          continue;
        }
        if (res->has_value()) co_return res;
        // nullopt: this node doesn't know the primary yet, try next unknown address
      }
    }
    co_return std::nullopt;
  }

  Conn &getMgmtdConn(flat::NodeId id) {
    auto &conn = mgmtds_[id];
    XLOGF_IF(DFATAL, conn.nodeId != id, "Invalid conn: expected NodeId = {}. actual = {}", id, conn.nodeId);
    return conn;
  }

  // probe primary in DFS from current primary or from all known mgmtds
  CoTryTask<std::optional<flat::NodeId>> probePrimary(ProbeContext &probeContext) {
    if (primaryMgmtdId_ != 0) {
      auto &conn = getMgmtdConn(primaryMgmtdId_);
      XLOGF(INFO,
            "MgmtdClient: start probe from potential primary {} {}",
            conn.nodeId,
            serde::toJsonString(conn.addrs));
      auto res = co_await probePrimary(probeContext, conn);
      if (res.hasError()) {
        if (res.error().code() != kSkipThisNode) co_return res;
      } else if (res->has_value()) {
        co_return res;
      }
      // nullopt or kSkipThisNode: continue to iterate all known mgmtds
    }
    for (auto &[id, conn] : mgmtds_) {
      XLOGF(INFO, "MgmtdClient: start probe from mgmtd {} {}", conn.nodeId, serde::toJsonString(conn.addrs));
      auto res = co_await probePrimary(probeContext, conn);
      if (res.hasError()) {
        if (res.error().code() != kSkipThisNode) co_return res;
      } else if (res->has_value()) {
        co_return res;
      }
      // nullopt or kSkipThisNode: continue to next mgmtd
    }
    co_return co_await probeUnknownAddrs(probeContext);
  }

  // probe primary in DFS from an address
  CoTryTask<std::optional<flat::NodeId>> probePrimary(net::Address addr) {
    ProbeContext probeContext;
    Conn conn;
    conn.addrs.push_back(addr);
    co_return co_await probePrimary(probeContext, conn);
  }

  void addMgmtd(flat::NodeId nodeId, std::vector<net::Address> addrs) {
    XLOGF(INFO, "MgmtdClient: found new mgmtd {} {}", nodeId, fmt::join(addrs, ","));
    for (auto addr : addrs) addrMap_[addr] = nodeId;
    Conn conn;
    conn.nodeId = nodeId;
    conn.addrs = std::move(addrs);
    mgmtds_[nodeId] = std::move(conn);
  }

  bool tryAddMgmtd(flat::NodeId nodeId, const std::vector<flat::ServiceGroupInfo> &serviceGroups) {
    if (mgmtds_.contains(nodeId)) return true;
    auto addresses = mgmtdAddresses(serviceGroups, config_);
    if (addresses.empty()) return false;
    addMgmtd(nodeId, std::move(addresses));
    return true;
  }

  // A follower of the current snapshot to ask: the one picked before while it stays eligible, otherwise a random
  // one. mgmtds_ only grows, so eligibility comes from the snapshot. The primary that issued the snapshot is never
  // HEARTBEAT_CONNECTED in it (it is PRIMARY_MGMTD, and it refuses a heartbeat with its own id, the only thing that
  // sets that status), so it is never picked, also not after it died while the client still holds its snapshot.
  // The believed primary is excluded by id too: it is a connected follower in a snapshot from before it took over.
  Conn *pickRelay(const flat::RoutingInfo &routingInfo) {
    auto eligible = [&](flat::NodeId id) {
      auto *node = routingInfo.getNode(id);
      return node && node->type == flat::NodeType::MGMTD && node->status == flat::NodeStatus::HEARTBEAT_CONNECTED &&
             id != primaryMgmtdId_ && mgmtds_.contains(id);
    };
    if (!eligible(relayId_)) {
      std::vector<flat::NodeId> candidates;
      for ([[maybe_unused]] const auto &[id, node] : routingInfo.nodes) {
        if (eligible(id)) candidates.push_back(id);
      }
      if (candidates.empty()) return nullptr;
      relayId_ = candidates[folly::Random::rand32(candidates.size())];
    }
    return &getMgmtdConn(relayId_);
  }

  // What a quick refusal (or a broken world) waits, and the most a slow refusal that is not a
  // broken world waits. See MgmtdClientCooldown.h; tests override both.
  Duration relayShortBase() const { return relayShortCooldownOverride_.value_or(config_.auto_refresh_interval()); }
  Duration relayCap() const {
    return relayCapOverride_.value_or(detail::relayCooldownCap(relayShortBase(), config_.routing_info_relay_timeout()));
  }

  // Asks a follower mgmtd for the refresh and reports how that went. When it did not complete the
  // refresh, the caller goes on to the primary as if the follower had not been asked: nothing here
  // is interpreted (no retry, no probing, primaryMgmtdId_ untouched), it only keeps later refreshes
  // away from followers, see the cooldown in refreshRoutingInfoImpl().
  CoTask<RelayOutcome> refreshViaFollower(const std::shared_ptr<flat::RoutingInfo> &curRoutingInfo,
                                          flat::RoutingInfoVersion currentVersion) {
    // instance = null / snapshot (accepted), error / timeout / not_newer (fell back to the primary).
    static monitor::CountRecorder relayCount("MgmtdClient.RoutingInfoRelay");
    // instance = why no follower was asked: disabled, cooldown, no_candidate, no_snapshot.
    static monitor::CountRecorder skipCount("MgmtdClient.RoutingInfoRelaySkip");
    // instance = the same results as the counter above: tells a slow failure (about the relay
    // timeout) from a quick one (a refusal in microseconds).
    static monitor::LatencyRecorder legLatency("MgmtdClient.RoutingInfoRelayLatency");
    auto record = [&](std::string_view result) {
      relayCount.addSample(1, monitor::instanceTagSet(std::string(result)));
    };

    auto timeout = config_.routing_info_relay_timeout();
    if (timeout == 0_s) {
      // Counted even when off: the metric shows that the binary has the follower path even while
      // the feature is disabled.
      skipCount.addSample(1, monitor::instanceTagSet("disabled"));
      co_return RelayOutcome{.kind = RelayAttempt::SkippedDisabled};
    }
    // A follower refuses version 0 (there is nothing to confirm it against): the first snapshot
    // comes from the primary.
    if (currentVersion == 0) {
      skipCount.addSample(1, monitor::instanceTagSet("no_snapshot"));
      co_return RelayOutcome{.kind = RelayAttempt::SkippedNoSnapshot};
    }
    if (SteadyClock::now() < relayRetryAfter_) {
      skipCount.addSample(1, monitor::instanceTagSet("cooldown"));
      co_return RelayOutcome{.kind = RelayAttempt::SkippedCooldown};
    }
    auto *conn = pickRelay(*curRoutingInfo);
    if (!conn) {
      skipCount.addSample(1, monitor::instanceTagSet("no_candidate"));
      co_return RelayOutcome{.kind = RelayAttempt::SkippedNoCandidate};
    }

    auto begin = SteadyClock::now();
    auto res = co_await conn->stub(*mgmtdStubFactory_)
                   .getRoutingInfoWithTimeout(mgmtd::GetRoutingInfoReq::create(clusterId_,
                                                                               currentVersion,
                                                                               flat::UserInfo{},
                                                                               /*allowFollower=*/true),
                                              timeout,
                                              config_.close_transport_on_timeout());
    auto legEnd = SteadyClock::now();
    auto took = Duration(legEnd - begin);
    // Accept only "no change" or a newer snapshot, whatever the follower sends: an older one
    // would be a version rollback.
    if (res.hasValue() && (!res->info || res->info->routingInfoVersion > currentVersion)) {
      auto result = res->info ? "snapshot" : "null";
      record(result);
      legLatency.addSample(took, monitor::instanceTagSet(std::string(result)));
      if (res->info) {
        XLOGF(INFO,
              "MgmtdClient: get new routing info version {} from follower {}",
              res->info->routingInfoVersion.toUnderType(),
              conn->nodeId);
      }
      updateRoutingInfo(std::move(res->info), curRoutingInfo, currentVersion);
      co_return RelayOutcome{.kind = RelayAttempt::Accepted, .took = took, .legEnd = legEnd, .result = result};
    }
    std::string_view result;
    Duration cooldownCost;
    if (res.hasValue()) {
      // A follower holding nothing newer answered: this one is broken, not slow.
      XLOGF(ERR,
            "MgmtdClient: follower {} answered routing info version {} to a request holding {}",
            conn->nodeId,
            res->info->routingInfoVersion.toUnderType(),
            currentVersion.toUnderType());
      result = "not_newer";
      cooldownCost = detail::relayNotNewerCooldown();
    } else {
      XLOGF(INFO, "MgmtdClient: follower {} did not answer, ask the primary: {}", conn->nodeId, res.error());
      result = res.error().code() == RPCCode::kTimeout ? "timeout" : "error";
      cooldownCost = detail::relayCostCooldown(took, relayShortBase(), relayCap(), relayJitterRatio_);
    }
    record(result);
    legLatency.addSample(took, monitor::instanceTagSet(std::string(result)));
    // The next attempt picks another follower: a sticky choice sends it to this one again.
    relayId_ = flat::NodeId(0);
    co_return RelayOutcome{.kind = RelayAttempt::Failed,
                           .took = took,
                           .cooldownCost = cooldownCost,
                           .legEnd = legEnd,
                           .result = result};
  }

  CoTryTask<void> refreshRoutingInfoImpl(bool force, std::string_view reason, bool viaFollower) {
    // Count each GetRoutingInfo refresh by its trigger source so the origins of routing info
    // traffic can be broken down on monitor. Tag keys reuse the existing counter columns:
    // instance = trigger reason, tag = force/normal.
    static monitor::CountRecorder refreshCount("MgmtdClient.RefreshRoutingInfoCount");
    {
      monitor::TagSet tags;
      tags.addTag(monitor::TagKey::kInstance, reason);
      tags.addTag(monitor::TagKey::kTag, force ? "force" : "normal");
      refreshCount.addSample(1, tags);
    }
    // instance = short / cost / capped / not_newer; tag = world_broken / cheap (short only).
    static monitor::CountRecorder cooldownCount("MgmtdClient.RoutingInfoRelayCooldown");

    auto currentInfo = getRoutingInfo();
    auto curRoutingInfo = currentInfo ? currentInfo->raw() : nullptr;
    auto currentVersion = curRoutingInfo ? curRoutingInfo->routingInfoVersion : flat::RoutingInfoVersion(0);

    // A change of the believed primary while the fallback runs means the world moved on, and a
    // cooldown taken in the old one no longer applies.
    auto gen = primaryGeneration_;
    RelayOutcome outcome;
    if (viaFollower && !force) {
      outcome = co_await refreshViaFollower(curRoutingInfo, currentVersion);
      if (outcome.kind == RelayAttempt::Accepted) co_return Void{};
    }

    auto res = co_await withRetry("RefreshRoutingInfo", [&](MgmtdStub &stub) -> CoTryTask<mgmtd::GetRoutingInfoRsp> {
      co_return co_await stub.getRoutingInfo(
          mgmtd::GetRoutingInfoReq::create(clusterId_, force ? flat::RoutingInfoVersion{0} : currentVersion),
          config_.close_transport_on_timeout());
    });
    if (outcome.kind == RelayAttempt::Failed) {
      // Decide the cooldown once, with the outcome of the fallback in hand: a broken world (the
      // primary failed too) waits one auto refresh interval; a world that moved on waits nothing;
      // otherwise what the attempt cost, anchored at its end so that a slow attempt does not
      // expire its own cooldown before the next refresh.
      auto tier = std::string_view{};
      auto tag = std::string_view{};
      auto cooldown = Duration::zero();
      if (res.hasError()) {
        tier = "short";
        tag = "world_broken";
        cooldown = detail::relayShortCooldown(relayShortBase(), relayJitterRatio_);
      } else if (primaryGeneration_ != gen) {
        // Cleared by setPrimaryMgmtdId() already; counted there.
      } else {
        cooldown = outcome.cooldownCost;
        if (outcome.result == "not_newer") {
          tier = "not_newer";
        } else if (outcome.took * 30 < relayShortBase()) {
          // A quick refusal costs about nothing: no reason to stay away longer.
          tier = "short";
          tag = "cheap";
        } else if (outcome.took * 30 < relayCap()) {
          tier = "cost";
        } else {
          tier = "capped";
        }
      }
      if (!tier.empty()) {
        if (tag.empty()) {
          cooldownCount.addSample(1, monitor::instanceTagSet(std::string(tier)));
        } else {
          cooldownCount.addSample(1, monitor::instanceTagSet(std::string(tier), std::string(tag)));
        }
      }
      relayRetryAfter_ = outcome.legEnd + cooldown;
    }
    CO_RETURN_ON_ERROR(res);
    if (res->info) {
      XLOGF(INFO, "MgmtdClient: get new routing info version {}", res->info->routingInfoVersion.toUnderType());
    }
    XLOGF(DBG, "MgmtdClient: get new routing info {}", serde::toJsonString(res->info));
    updateRoutingInfo(std::move(res->info), std::move(curRoutingInfo), currentVersion);
    co_return Void{};
  }

  void updateRoutingInfo(std::shared_ptr<flat::RoutingInfo> newRoutingInfo,
                         std::shared_ptr<flat::RoutingInfo> curRoutingInfo,
                         flat::RoutingInfoVersion currentVersion) {
    if (newRoutingInfo) {
      XLOGF_IF(FATAL,
               currentVersion > newRoutingInfo->routingInfoVersion,
               "RoutingInfoVersion rollback from {} to {}",
               currentVersion.toUnderType(),
               newRoutingInfo->routingInfoVersion.toUnderType());

      std::vector<flat::NodeId> connectingNodes;
      for ([[maybe_unused]] const auto &[id, node] : newRoutingInfo->nodes) {
        if (node.status == flat::NodeStatus::HEARTBEAT_CONNECTING) {
          connectingNodes.push_back(id);
        }
        tryAddMgmtd(node.app.nodeId, node.app.serviceGroups);
      }
      if (!config_.accept_incomplete_routing_info_during_mgmtd_bootstrapping() && newRoutingInfo->bootstrapping &&
          !connectingNodes.empty() && curRoutingInfo != nullptr) {
        // discard incomplete RoutingInfo and keep the previous snapshot; always accept the
        // first snapshot so a freshly started client is not blocked during bootstrap.
        XLOGF(WARN,
              "MgmtdClient: discard incomplete routing info version {}, [{}] still connecting",
              newRoutingInfo->routingInfoVersion,
              fmt::join(connectingNodes, ","));
        return;
      }
    }
    auto ri = std::make_shared<RoutingInfo>(newRoutingInfo ? newRoutingInfo : curRoutingInfo, SteadyClock::now());
    routingInfo_.store(ri, std::memory_order_release);

    // Sample the routing info version held after every successful refresh (including
    // "unchanged" responses), so the version spread across the fleet can be observed on monitor.
    static monitor::DistributionRecorder versionDist("MgmtdClient.RoutingInfoVersion");
    if (ri->raw()) {
      versionDist.addSample(static_cast<double>(ri->raw()->routingInfoVersion.toUnderType()));
    }

    if (newRoutingInfo) {
      auto listenersPtr = routingInfoListeners_.rlock();
      for (const auto &[_, listener] : *listenersPtr) {
        listener(ri);
      }
    }
  }

  CoTryTask<mgmtd::HeartbeatRsp> heartbeat() {
    auto [item, waitItem] = WorkItem::makeItemWithWaiter<HeartbeatWorkItem>();
    CO_RETURN_ON_ERROR(tryEnqueue(std::move(item)));
    co_return co_await std::move(waitItem);
  }

  Result<Void> triggerHeartbeat() {
    auto item = WorkItem::makeItem<HeartbeatWorkItem>();
    return tryEnqueue(std::move(item));
  }

  struct HeartbeatOp : core::ServiceOperationWithMetric<"MgmtdClient", "Heartbeat", "op"> {
    String toStringImpl() const final { return "Heartbeat"; }

    CoTryTask<mgmtd::HeartbeatRsp> handle(Impl &impl) { return impl.heartbeatImpl(/*retryable=*/true); }
  };

  struct RefreshOp : core::ServiceOperationWithMetric<"MgmtdClient", "RefreshRoutingInfo", "op"> {
    RefreshOp(bool force, std::string_view reason, bool viaFollower)
        : force_(force),
          reason_(reason),
          viaFollower_(viaFollower) {}

    String toStringImpl() const final { return fmt::format("RefreshRoutingInfo force={} reason={}", force_, reason_); }

    CoTryTask<void> handle(Impl &impl) { return impl.refreshRoutingInfoImpl(force_, reason_, viaFollower_); }

    bool force_;
    String reason_;
    bool viaFollower_;
  };

  CoTryTask<mgmtd::HeartbeatRsp> heartbeatImpl(bool retryable) {
    if (!heartbeatInfo_) {
      auto appInfo = appInfo_.load(std::memory_order_acquire);
      if (!appInfo) {
        XLOGF(ERR, "MgmtdClient: Heartbeat AppInfo not set, can't send heartbeat");
        co_return makeError(StatusCode::kInvalidArg, "AppInfo not set");
      }

      heartbeatInfo_ = std::make_unique<flat::HeartbeatInfo>(*appInfo);
    }
    auto payload = heartbeatPayload_.load(std::memory_order_acquire);
    if (!payload) {
      XLOGF(ERR, "MgmtdClient: Heartbeat Payload not set, can't send heartbeat");
      co_return makeError(StatusCode::kInvalidArg, "Payload not set");
    }
    heartbeatInfo_->set(*payload);
    configStatusGetter_.withRLock([&](auto &func) { heartbeatInfo_->configStatus = func(); });

    auto req = mgmtd::HeartbeatReq::create(clusterId_, *heartbeatInfo_, UtcClock::now());
    XLOGF(DBG3, "MgmtdClient: HeartbeatReq {:?}", req);

    auto res = co_await withRetry("Heartbeat", [&](MgmtdStub &stub) -> CoTryTask<mgmtd::HeartbeatRsp> {
      // Re-stamp the timestamp on every (re)try. withRetry may reprobe a new primary and resend
      // this same request across a failover; without refreshing, a queued/retried heartbeat can
      // arrive tens of seconds stale and be rejected by the server's heartbeat_timestamp_valid_window
      // even when clocks are perfectly in sync.
      req.timestamp = UtcClock::now();
      XLOGF(DBG3, "MgmtdClient: Heartbeat send ...");
      co_return co_await stub.heartbeat(req, config_.close_transport_on_timeout());
    });

    if (res.hasError()) {
      XLOGF(ERR, "MgmtdClient: Heartbeat failed: {}", res.error());
      if (res.error().code() == MgmtdCode::kHeartbeatVersionStale) {
        uint64_t v = 0;
        auto result = scn::scan(String(res.error().message()), "{}", v);
        if (result) {
          heartbeatInfo_->hbVersion = flat::HeartbeatVersion(v + 1);
        } else {
          heartbeatInfo_->hbVersion = flat::HeartbeatVersion(heartbeatInfo_->hbVersion + 1);
        }
        if (retryable) {
          co_return co_await heartbeatImpl(/*retryable=*/false);
        }
      }
    } else {
      XLOGF(DBG3, "MgmtdClient: Heartbeat succeeded");
      heartbeatInfo_->hbVersion = flat::HeartbeatVersion(heartbeatInfo_->hbVersion + 1);
      if (res->config) {
        auto listener = serverConfigListener_.load(std::memory_order_acquire);
        // do not update config version when listener return false
        if (!listener || (*listener)(res->config->content, fmt::format("{}", res->config->configVersion))) {
          if (!listener) {
            XLOGF(WARN, "MgmtdClient: discard new config since no listener found");
          }
          heartbeatInfo_->configVersion = res->config->configVersion;
        }
      }
    }
    co_return res;
  }

  UtcTime startTime_ = UtcClock::now();
  String clusterId_;
  std::unique_ptr<MgmtdStubFactory> mgmtdStubFactory_;
  const Config &config_;

  folly::atomic_shared_ptr<RoutingInfo> routingInfo_;
  folly::Synchronized<std::map<String, RoutingInfoListener, std::less<>>> routingInfoListeners_;
  folly::atomic_shared_ptr<ConfigListener> serverConfigListener_;
  folly::atomic_shared_ptr<flat::AppInfo> appInfo_;
  folly::atomic_shared_ptr<HeartbeatPayload> heartbeatPayload_;
  folly::atomic_shared_ptr<ClientSessionPayload> clientSessionPayload_;
  folly::atomic_shared_ptr<ConfigListener> clientConfigListener_;
  std::unique_ptr<mgmtd::ExtendClientSessionReq> clientSessionReq_;

  robin_hood::unordered_map<net::Address, flat::NodeId> addrMap_;
  robin_hood::unordered_map<flat::NodeId, Conn> mgmtds_;
  flat::NodeId primaryMgmtdId_{0};
  flat::NodeId knownPrimaryMgmtdId_{0};  // the last primaryMgmtdId_ that was not 0

  // Follower routing info, see refreshViaFollower(). Only touched by the actor.
  flat::NodeId relayId_{0};        // the follower to ask, 0 = pick one
  SteadyTime relayRetryAfter_{};   // no follower is asked before this
  uint64_t primaryGeneration_{0};  // bumped when the primary becomes another node than the last one known
  std::optional<Duration> relayShortCooldownOverride_;
  std::optional<Duration> relayCapOverride_;
  double relayJitterRatio_ = 0.2;

  folly::coro::BoundedQueue<std::unique_ptr<WorkItem>, false, true> workItems_;

  std::unique_ptr<BackgroundRunner> backgroundRunner_;
  std::unique_ptr<flat::HeartbeatInfo> heartbeatInfo_;

  std::mutex backgroundRunningMu;
  bool backgroundRunning{false};
  std::atomic<bool> stopping_{true};
  std::mutex authMu_;
  size_t activeAuth_ = 0;
  std::shared_ptr<folly::coro::Baton> authDrained_;
  std::mutex asyncRefreshMu_;
  folly::SemiFuture<Result<Void>> asyncRefreshTask_{folly::SemiFuture<Result<Void>>::makeEmpty()};
  folly::Executor *backgroundExecutor_{nullptr};

  detail::MgmtdClientHeartbeatMonitor heartbeatMonitor_;
  std::atomic<uint32_t> autoRefreshFailures_{0};  // consecutive RoutingInfo refresh failures, for backoff

  folly::Synchronized<ConfigStatusGetter> configStatusGetter_{[] { return ApplicationBase::getConfigStatus(); }};
};

namespace {
#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype)             \
  struct Name##Op : core::ServiceOperationWithMetric<"MgmtdClient", #Name, "op"> {          \
    using ReqType = mgmtd::reqtype;                                                         \
    using ResType = mgmtd::rsptype;                                                         \
                                                                                            \
    template <typename... Args>                                                             \
    Name##Op(Args &&...args)                                                                \
        : req(ReqType::create(std::forward<Args>(args)...)) {}                              \
                                                                                            \
    std::string_view methodName() const { return #Name; }                                   \
    String toStringImpl() const final { return #Name; }                                     \
                                                                                            \
    CoTryTask<ResType> handle(Impl &impl) {                                                 \
      co_return co_await impl.withRetry(#Name, [&](MgmtdStub &stub) -> CoTryTask<ResType> { \
        co_return co_await stub.name(req, impl.config_.close_transport_on_timeout());       \
      });                                                                                   \
    }                                                                                       \
                                                                                            \
    ReqType req;                                                                            \
  };
#include "fbs/mgmtd/MgmtdServiceDef.h"
}  // namespace

MgmtdClient::MgmtdClient(String clusterId, std::unique_ptr<MgmtdStubFactory> stubFactory, const Config &config) {
  impl_ = std::make_unique<Impl>(std::move(clusterId), std::move(stubFactory), config);
}

MgmtdClient::~MgmtdClient() { impl_.reset(); }

CoTask<void> MgmtdClient::start(folly::Executor *backgroundExecutor, bool startBackground) {
  co_await impl_->start(backgroundExecutor, startBackground);
}

CoTask<void> MgmtdClient::startBackgroundTasks() { co_await impl_->startBackgroundTasks(); }

CoTask<void> MgmtdClient::stop() { co_await impl_->stop(); }

std::shared_ptr<RoutingInfo> MgmtdClient::getRoutingInfo() { return impl_->getRoutingInfo(); }

const String &MgmtdClient::clusterId() const { return impl_->clusterId_; }

CoTryTask<void> MgmtdClient::refreshRoutingInfo(bool force, std::string_view reason, bool async) {
  co_return co_await impl_->refreshRoutingInfo(force, reason, async);
}

Result<Void> MgmtdClient::triggerRoutingInfoRefresh(std::string_view reason) {
  return impl_->triggerRoutingInfoRefresh(/*force=*/false, reason);
}

CoTryTask<void> MgmtdClient::autoRefreshRoutingInfoForTest() { co_return co_await impl_->autoRefreshRoutingInfo(); }

void MgmtdClient::setRoutingInfoRelayCooldownForTest(Duration shortCooldown) {
  setRoutingInfoRelayCooldownForTest(shortCooldown, shortCooldown);
}

void MgmtdClient::setRoutingInfoRelayCooldownForTest(Duration shortCooldown, Duration cap) {
  impl_->relayShortCooldownOverride_ = shortCooldown;
  impl_->relayCapOverride_ = cap;
}

void MgmtdClient::setRoutingInfoRelayJitterForTest(double ratio) { impl_->relayJitterRatio_ = ratio; }

CoTryTask<mgmtd::HeartbeatRsp> MgmtdClient::heartbeat() { co_return co_await impl_->heartbeat(); }

CoTryTask<mgmtd::ValidateStorageAdminRsp> MgmtdClient::validateStorageAdmin(flat::UserInfo userInfo, Duration timeout) {
  if (timeout <= Duration::zero()) co_return makeError(RPCCode::kTimeout, "Storage admin validation deadline expired");
  const auto deadline = RelativeTime::now() + timeout;
  const auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  std::shared_ptr<folly::coro::Baton> authDrained;
  {
    auto lock = std::lock_guard(impl_->authMu_);
    if (impl_->stopping_.load()) co_return makeError(MgmtdClientCode::kExit);
    if (impl_->activeAuth_++ == 0) impl_->authDrained_ = std::make_shared<folly::coro::Baton>();
    authDrained = impl_->authDrained_;
  }
  auto authGuard = folly::makeGuard([impl = impl_.get(), authDrained] {
    bool drained;
    {
      auto lock = std::lock_guard(impl->authMu_);
      drained = --impl->activeAuth_ == 0;
    }
    if (drained) authDrained->post();
  });

  // Only immutable configuration and the atomic routing snapshot are read here.
  // Do not enter the actor or access its mutable primary/connection state: a slow
  // authorization must not delay heartbeats or routing refreshes.
  auto routing = impl_->getRoutingInfo();
  auto candidates = mgmtdCandidates(impl_->config_, routing && routing->raw() ? routing->raw().get() : nullptr);
  if (candidates.empty()) co_return makeError(MgmtdClientCode::kPrimaryMgmtdNotFound, "No mgmtd validation endpoint");

  auto request = mgmtd::ValidateStorageAdminReq::create(impl_->clusterId_, userInfo);
  Status lastError = Status(RPCCode::kConnectFailed);
  for (auto &addresses : candidates) {
    if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
    if (impl_->stopping_.load()) co_return makeError(MgmtdClientCode::kExit);
    auto remaining = deadline - RelativeTime::now();
    if (remaining <= Duration::zero()) {
      co_return makeError(RPCCode::kTimeout, "Storage admin validation deadline expired");
    }
    auto stub = impl_->mgmtdStubFactory_->create(net::AddressList::from(addresses));
    remaining = deadline - RelativeTime::now();
    if (remaining <= Duration::zero())
      co_return makeError(RPCCode::kTimeout, "Storage admin validation deadline expired");
    // Drain the bounded message RPC before releasing ClientContext's waiter.
    // Cancellation still prevents a successful reply from authorizing anything.
    auto called = co_await folly::coro::co_awaitTry(
        folly::coro::co_withCancellation(CancellationToken{}, stub->validateStorageAdmin(request, remaining)));
    if (cancellation.isCancellationRequested() || called.hasException<OperationCancelled>()) {
      co_return makeError(StatusCode::kInterrupted);
    }
    if (called.hasException()) co_return makeError(StatusCode::kUnknown, "Storage admin validation RPC failed");
    if (impl_->stopping_.load()) co_return makeError(MgmtdClientCode::kExit);
    auto result = std::move(called).value();
    // A late success must never authorize the storage operation.
    if (RelativeTime::now() >= deadline) {
      co_return makeError(RPCCode::kTimeout, "Storage admin validation deadline expired");
    }
    if (result || !retryStorageAdminValidation(result.error().code())) co_return result;
    lastError = std::move(result.error());
  }
  co_return makeError(std::move(lastError));
}

Result<Void> MgmtdClient::triggerHeartbeat() { return impl_->triggerHeartbeat(); }

void MgmtdClient::setAppInfoForHeartbeat(flat::AppInfo info) {
  impl_->appInfo_.store(std::make_shared<flat::AppInfo>(std::move(info)), std::memory_order_release);
}

bool MgmtdClient::addRoutingInfoListener(String name, RoutingInfoListener listener) {
  auto mapPtr = impl_->routingInfoListeners_.wlock();
  return mapPtr->try_emplace(name, std::move(listener)).second;
}

bool MgmtdClient::removeRoutingInfoListener(std::string_view name) {
  auto mapPtr = impl_->routingInfoListeners_.wlock();
  auto it = mapPtr->find(name);
  if (it == mapPtr->end()) {
    return false;
  }
  mapPtr->erase(it);
  return true;
}

void MgmtdClient::setServerConfigListener(ConfigListener listener) {
  impl_->serverConfigListener_.store(std::make_shared<ConfigListener>(std::move(listener)), std::memory_order_release);
}

void MgmtdClient::setServerConfigStatusGetter(ConfigStatusGetter getter) {
  auto guard = impl_->configStatusGetter_.wlock();
  *guard = std::move(getter);
}

void MgmtdClient::setHeartbeatFailureCallback(HeartbeatFailureCallback callback) {
  impl_->heartbeatMonitor_.setCallback(std::move(callback));
}

void MgmtdClient::setClientConfigListener(ConfigListener listener) {
  impl_->clientConfigListener_.store(std::make_shared<ConfigListener>(std::move(listener)), std::memory_order_release);
}

void MgmtdClient::updateHeartbeatPayload(HeartbeatPayload payload) {
  impl_->heartbeatPayload_.store(std::make_shared<HeartbeatPayload>(std::move(payload)), std::memory_order_release);
}

CoTryTask<mgmtd::SetChainsRsp> MgmtdClient::setChains(const flat::UserInfo &userInfo,
                                                      const std::vector<flat::ChainSetting> &chains) {
  SetChainsOp op(impl_->clusterId_, chains, userInfo);
  co_return co_await impl_->invoke(op);
}

CoTryTask<mgmtd::SetChainTableRsp> MgmtdClient::setChainTable(const flat::UserInfo &userInfo,
                                                              flat::ChainTableId tableId,
                                                              const std::vector<flat::ChainId> &chains,
                                                              const String &desc) {
  SetChainTableOp op(impl_->clusterId_, tableId, chains, desc, userInfo);
  co_return co_await impl_->invoke(op);
}

CoTryTask<mgmtd::ListClientSessionsRsp> MgmtdClient::listClientSessions(bool onlyHeartbeats) {
  ListClientSessionsOp op(impl_->clusterId_, flat::UserInfo{}, onlyHeartbeats);
  co_return co_await impl_->invoke(op);
}

CoTryTask<void> MgmtdClient::extendClientSession() {
  Impl::ExtendClientSessionOp op;
  co_return co_await impl_->invoke(op);
}

void MgmtdClient::setClientSessionPayload(ClientSessionPayload payload) {
  impl_->clientSessionPayload_.store(std::make_shared<ClientSessionPayload>(std::move(payload)),
                                     std::memory_order_release);
}

CoTryTask<flat::ConfigVersion> MgmtdClient::setConfig(const flat::UserInfo &userInfo,
                                                      flat::NodeType nodeType,
                                                      const String &content,
                                                      const String &desc) {
  SetConfigOp op(impl_->clusterId_, nodeType, content, desc, userInfo);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return res->configVersion;
}

CoTryTask<std::optional<flat::ConfigInfo>> MgmtdClient::getConfig(flat::NodeType nodeType,
                                                                  flat::ConfigVersion version,
                                                                  bool exactVersion) {
  GetConfigOp op(impl_->clusterId_, nodeType, version, exactVersion);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->info);
}

CoTryTask<RHStringHashMap<flat::ConfigVersion>> MgmtdClient::getConfigVersions() {
  GetConfigVersionsOp op(impl_->clusterId_);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->versions);
}

CoTryTask<void> MgmtdClient::enableNode(const flat::UserInfo &userInfo, flat::NodeId nodeId) {
  EnableNodeOp op(impl_->clusterId_, nodeId, userInfo);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::disableNode(const flat::UserInfo &userInfo, flat::NodeId nodeId) {
  DisableNodeOp op(impl_->clusterId_, nodeId, userInfo);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::registerNode(const flat::UserInfo &userInfo, flat::NodeId nodeId, flat::NodeType type) {
  RegisterNodeOp op(impl_->clusterId_, nodeId, type, userInfo);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::unregisterNode(const flat::UserInfo &userInfo, flat::NodeId nodeId) {
  UnregisterNodeOp op(impl_->clusterId_, nodeId, userInfo);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<flat::NodeInfo> MgmtdClient::setNodeTags(const flat::UserInfo &userInfo,
                                                   flat::NodeId nodeId,
                                                   const std::vector<flat::TagPair> &tags,
                                                   flat::SetTagMode mode) {
  SetNodeTagsOp op(impl_->clusterId_, nodeId, tags, mode, userInfo);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->info);
}

CoTryTask<std::vector<flat::TagPair>> MgmtdClient::setUniversalTags(const flat::UserInfo &userInfo,
                                                                    const String &universalId,
                                                                    const std::vector<flat::TagPair> &tags,
                                                                    flat::SetTagMode mode) {
  SetUniversalTagsOp op(impl_->clusterId_, universalId, tags, mode, userInfo);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->tags);
}

CoTryTask<std::vector<flat::TagPair>> MgmtdClient::getUniversalTags(const String &universalId) {
  GetUniversalTagsOp op(impl_->clusterId_, universalId);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->tags);
}

CoTryTask<std::vector<mgmtd::UniversalTagsEntry>> MgmtdClient::listUniversalTags(const String &prefix) {
  ListUniversalTagsOp op(impl_->clusterId_, prefix);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->entries);
}

CoTryTask<mgmtd::GetClientSessionRsp> MgmtdClient::getClientSession(const String &clientId) {
  GetClientSessionOp op(impl_->clusterId_, clientId);
  co_return co_await impl_->invoke(op);
}

CoTryTask<flat::ChainInfo> MgmtdClient::rotateLastSrv(const flat::UserInfo &userInfo, flat::ChainId chainId) {
  co_return co_await rotateLastSrv(userInfo, chainId, std::nullopt);
}

CoTryTask<flat::ChainInfo> MgmtdClient::rotateLastSrv(const flat::UserInfo &userInfo,
                                                      flat::ChainId chainId,
                                                      const std::optional<flat::TargetId> &first) {
  RotateLastSrvOp op(impl_->clusterId_, chainId, userInfo, first);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->chain);
}

CoTryTask<flat::ChainInfo> MgmtdClient::rotateAsPreferredOrder(const flat::UserInfo &userInfo, flat::ChainId chainId) {
  RotateAsPreferredOrderOp op(impl_->clusterId_, chainId, userInfo);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->chain);
}

CoTryTask<flat::ChainInfo> MgmtdClient::setPreferredTargetOrder(
    const flat::UserInfo &userInfo,
    flat::ChainId chainId,
    const std::vector<flat::TargetId> &preferredTargetOrder) {
  SetPreferredTargetOrderOp op(impl_->clusterId_, chainId, preferredTargetOrder, userInfo);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->chain);
}

CoTryTask<mgmtd::ListOrphanTargetsRsp> MgmtdClient::listOrphanTargets() {
  ListOrphanTargetsOp op(impl_->clusterId_);
  co_return co_await impl_->invoke(op);
}

CoTryTask<flat::ChainInfo> MgmtdClient::updateChain(const flat::UserInfo &userInfo,
                                                    flat::ChainId cid,
                                                    flat::TargetId tid,
                                                    mgmtd::UpdateChainReq::Mode mode) {
  UpdateChainOp op(impl_->clusterId_, userInfo, cid, tid, mode);
  auto res = co_await impl_->invoke(op);
  CO_RETURN_ON_ERROR(res);
  co_return std::move(res->chain);
}

CoTryTask<void> MgmtdClient::removeChain(const flat::UserInfo &userInfo, flat::ChainId chainId) {
  RemoveChainOp op(impl_->clusterId_, userInfo, chainId);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::addCrEcMapping(const flat::UserInfo &userInfo, const flat::CrEcMappingInfo &info) {
  AddCrEcMappingOp op(impl_->clusterId_, userInfo, info);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::removeCrEcMapping(const flat::UserInfo &userInfo, flat::CrEcMappingId id) {
  RemoveCrEcMappingOp op(impl_->clusterId_, userInfo, id);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::updateCrEcMapping(const flat::UserInfo &userInfo,
                                               flat::CrEcMappingId id,
                                               flat::ChainTableVersion crChainTableVersion,
                                               flat::ChainTableVersion ecChainTableVersion) {
  UpdateCrEcMappingOp op(impl_->clusterId_, userInfo, id, crChainTableVersion, ecChainTableVersion);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));
  co_return Void{};
}

CoTryTask<void> MgmtdClient::disableTarget(const flat::UserInfo &userInfo, const flat::TargetId targetId) {
  auto timestamp = UtcTime::now();

  DisableTargetOp op(impl_->clusterId_, userInfo, targetId, timestamp);
  CO_RETURN_ON_ERROR(co_await impl_->invoke(op));

  auto count = std::max(size_t(impl_->config_.disable_target_timeout() / 100_ms), 1000ul);
  for (auto i = 0ul; i < count; ++i) {
    if (i % 10 == 0) {
      // Non-forced: every state change we wait for bumps the routing info
      // version, and forced full fetches would hammer the primary.
      co_await refreshRoutingInfo(false, "disable_target_wait");
    }

    auto routingInfo = getRoutingInfo();
    auto target = routingInfo->getTarget(targetId);
    if (!target) {
      co_return makeError(MgmtdCode::kTargetNotFound);
    }

    if (target->disabled && target->disabledTimestamp == target->disabledPersistTimestamp &&
        target->disabledTimestamp >= timestamp && target->localState == flat::LocalTargetState::OFFLINE) {
      co_return Void{};
    }

    co_await folly::coro::sleep(100_ms);
  }

  co_return makeError(RPCCode::kTimeout, fmt::format("disable target {} timeout", targetId));
}

}  // namespace hf3fs::client
