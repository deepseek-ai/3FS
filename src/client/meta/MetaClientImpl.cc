#include "MetaClientImpl.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <fmt/format.h>
#include <folly/Math.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/functional/Partial.h>
#include <folly/futures/Future.h>
#include <folly/io/async/Request.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ServerSelectionStrategy.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/serde/MessagePacket.h"
#include "common/serde/Service.h"
#include "common/utils/Address.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/RequestInfo.h"
#include "common/utils/Result.h"
#include "common/utils/SemaphoreGuard.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "common/utils/SysResource.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "fbs/meta/Utils.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fmt/core.h"
#include "stubs/MetaService/IMetaServiceStub.h"

#define OPTIONAL_TIME(opt) ((opt) ? std::optional(UtcClock::now()) : std::nullopt)
#define OPTIONAL_SESSION(sessionId) \
  ((sessionId).has_value() ? std::optional(meta::SessionInfo(clientId_, *sessionId)) : std::nullopt)

#define RETURN_VOID [](auto &) { return Void{}; }
#define EXTRACT(name) [](auto &rsp) { return std::move(rsp.name); }

#define CHECK_REQUEST(varName)                                          \
  do {                                                                  \
    if (auto result = varName.valid(); UNLIKELY(result.hasError())) {   \
      auto rpcName = MetaSerde<>::getRpcName(varName);                  \
      XLOGF(WARN, "{} invalid req, error {}", rpcName, result.error()); \
      CO_RETURN_ERROR(result);                                          \
    }                                                                   \
  } while (0)

#define CHECK_READONLY()                                                                \
  do {                                                                                  \
    if (UNLIKELY(readonlyChecker_ && readonlyChecker_(userInfo))) {                     \
      co_return makeError(StatusCode::kReadOnlyMode, "MetaClient is in readonly mode"); \
    }                                                                                   \
  } while (0)

#define RECORD_LATENCY(latency)                                                                                       \
  auto FB_ANONYMOUS_VARIABLE(guard) = folly::makeGuard([lat = &(latency), begin = std::chrono::steady_clock::now()] { \
    lat->addSample(std::chrono::steady_clock::now() - begin);                                                         \
  })

#define RECORD_TIMESATAMP(name, result, timestamp)                                                             \
  do {                                                                                                         \
    auto &&r = result;                                                                                         \
    if (r || hf3fs::StatusCode::typeOf(r.error().code()) != hf3fs::StatusCodeType::RPC) {                      \
      inflightTime.addSample(timestamp.inflightLatency(), {{monitor::TagKey::kInstance, std::string(name)}});  \
      serverLatency.addSample(timestamp.serverLatency(), {{monitor::TagKey::kInstance, std::string(name)}});   \
      networkLatency.addSample(timestamp.networkLatency(), {{monitor::TagKey::kInstance, std::string(name)}}); \
    }                                                                                                          \
  } while (0)

#define ASSERT_NO_REQUEST_CONTEXT()                                            \
  do {                                                                         \
    auto ctx = folly::RequestContext::try_get();                               \
    XLOGF_IF(FATAL, ctx != nullptr, "RequestContext {} != NULL", (void *)ctx); \
  } while (0)

namespace hf3fs::meta::client {

using namespace stubs;

namespace {
monitor::CountRecorder serverError("meta_client.server_error");
monitor::CountRecorder reqRejected("meta_client.req_rejected");
monitor::LatencyRecorder getServerLatency("meta_client.get_server");
monitor::DistributionRecorder truncateIters("meta_client.truncate_iters");

monitor::LatencyRecorder inflightTime{"meta_client.inflight_time"};
monitor::LatencyRecorder serverLatency{"meta_client.server_latency"};
monitor::LatencyRecorder networkLatency{"meta_client.network_latency"};

// atime collector metrics
monitor::CountRecorder atimeReceived("meta_client.atime_received");
monitor::CountRecorder atimeDedupFiltered("meta_client.atime_dedup_filtered");
monitor::CountRecorder atimeBufferDropped("meta_client.atime_buffer_dropped");
monitor::CountRecorder atimeFlushTotal("meta_client.atime_flush_total");
monitor::CountRecorder atimeFlushedInodes("meta_client.atime_flushed_inodes");
monitor::CountRecorder atimeFlushFailed("meta_client.atime_flush_failed");
monitor::LatencyRecorder atimeFlushLatency("meta_client.atime_flush_latency");
monitor::ValueRecorder atimeBufferSize("meta_client.atime_buffer_size");
monitor::ValueRecorder atimeDedupSize("meta_client.atime_dedup_size");

FileOperation::Recorder recorder("meta_client");
monitor::OperationRecorder lazyEofResolve("meta_client.lazy_eof.resolve", std::nullopt, true);

unsigned int oflags_to_x86(unsigned int flags) {
#if defined(__arm__) || defined(__aarch64__)
  unsigned int x86_flags = flags & ~(O_DIRECTORY | O_NOFOLLOW | O_DIRECT | O_LARGEFILE);

  if (flags & 0040000) x86_flags |= 0200000;  // O_DIRECTORY
  if (flags & 0100000) x86_flags |= 0400000;  // O_NOFOLLOW
  if (flags & 0200000) x86_flags |= 0040000;  // O_DIRECT
  // if (flags & 0400000) x86_flags |= 0100000;  // O_LARGEFILE

  return x86_flags;
#else
  static_assert(O_DIRECTORY == 0200000);
  static_assert(O_NOFOLLOW == 0400000);
  static_assert(O_DIRECT == 0040000);
  // static_assert(O_LARGEFILE == 0100000);
  return flags;
#endif
}

}  // namespace

Result<std::shared_ptr<MetaClientImpl>> MetaClientImpl::create(ClientId clientId,
                                                               const Config &config,
                                                               std::shared_ptr<ICommonMgmtdClient> mgmtd,
                                                               std::shared_ptr<storage::client::StorageClient> storage,
                                                               bool dynStripe,
                                                               ReadonlyChecker readonlyChecker) {
  auto netClient = std::make_unique<net::Client>(config.net_client(), "MetaCli");
  RETURN_ON_ERROR(netClient->start("MetaCli"));
  auto factory = std::make_unique<StubFactory>(
      [client = netClient.get()](net::AddressList addresses) { return client->serdeCtx(std::move(addresses)); });
  auto client = std::make_shared<MetaClientImpl>(clientId,
                                                 config,
                                                 std::move(factory),
                                                 std::move(mgmtd),
                                                 std::move(storage),
                                                 dynStripe,
                                                 std::move(readonlyChecker));
  client->netClient_ = std::move(netClient);
  client->startBackgroundTasks(client->netClient_->tpg().bgThreadPool());
  return client;
}

MetaClientImpl::~MetaClientImpl() { stop(); }

MetaClientImpl::MetaClientImpl(ClientId clientId,
                               const Config &config,
                               std::unique_ptr<StubFactory> factory,
                               std::shared_ptr<ICommonMgmtdClient> mgmtd,
                               std::shared_ptr<storage::client::StorageClient> storage,
                               bool dynStripe,
                               ReadonlyChecker readonlyChecker)
    : clientId_(clientId),
      config_(config),
      dynStripe_(dynStripe),
      readonlyChecker_(std::move(readonlyChecker)),
      factory_(std::move(factory)),
      mgmtd_(std::move(mgmtd)),
      storage_(std::move(storage)),
      serverSelection_(),
      onConfigUpdated_(),
      concurrentReqSemaphore_(config_.max_concurrent_requests()),
      statVersionCache_(config_.stat_version_cache_size(),
                        config_.stat_version_cache_shards(),
                        config_.stat_version_cache_eviction().policy()) {
  statVersionCache_.setS3Fifo(config_.stat_version_cache_eviction().s3fifo());
  auto podName = SysResource::hostname(false);
  auto hostName = SysResource::hostname(true);
  XLOGF_IF(ERR, podName.hasError(), "Failed to get pod name, error {}", podName.error());
  XLOGF_IF(ERR, hostName.hasError(), "Failed to get host name, error {}", hostName.error());
  if (podName.hasValue() && hostName.hasValue()) {
    if (*podName != *hostName) {
      clientId_.hostname = fmt::format("{}@{}", *podName, *hostName);
    } else {
      clientId_.hostname = *podName;
    }
  }

  assert(mgmtd_);
  assert(factory_);
  serverSelection_ = ServerSelectionStrategy::create(config.selection_mode(), mgmtd_, config.network_type());
  onConfigUpdated_ = config_.addCallbackGuard([this]() {
    auto strategy = serverSelection_.load();
    if (strategy->mode() != config_.selection_mode() || strategy->addrType() != config_.network_type()) {
      XLOGF(INFO,
            "MetaClient turn to server selection mode {}, network {}",
            magic_enum::enum_name(config_.selection_mode()),
            magic_enum::enum_name(config_.network_type()));
      serverSelection_ = ServerSelectionStrategy::create(config_.selection_mode(), mgmtd_, config_.network_type());
    }
    if (config_.max_concurrent_requests() != concurrentReqSemaphore_.getUsableTokens()) {
      concurrentReqSemaphore_.changeUsableTokens(config_.max_concurrent_requests());
    }
    statVersionCache_.setS3Fifo(config_.stat_version_cache_eviction().s3fifo());
  });
}

void MetaClientImpl::start(CPUExecutorGroup &exec) {
  if (netClient_) {
    XLOG(ERR, "MetaClient owns its transport and background executors; external start is not supported");
    return;
  }
  startBackgroundTasks(exec);
}

void MetaClientImpl::startBackgroundTasks(CPUExecutorGroup &exec) {
  if (bgRunner_) return;
  bgCloser_ = std::make_unique<CoroutinesPool<CloseTask>>(config_.background_closer().coroutine_pool());
  bgCloser_->start(folly::partial(&MetaClientImpl::runCloseTask, this), exec);

  bgRunner_ = std::make_unique<BackgroundRunner>(&exec.pickNext());
  bgRunner_->start("ScanCloseTask",
                   folly::partial(&MetaClientImpl::scanCloseTask, this),
                   config_.background_closer().task_scan_getter());
  bgRunner_->start("CheckServer",
                   folly::partial(&MetaClientImpl::checkServers, this),
                   config_.check_server_interval_getter());
  bgRunner_->start("FlushAtime", folly::partial(&MetaClientImpl::flushAtime, this), [this]() {
    return config_.atime_collector().check_interval() * folly::Random::randDouble(0.7, 1.3);
  });
  if (statVersionCache_.enabled())
    bgRunner_->start("ReleaseStatCopies", folly::partial(&MetaClientImpl::releaseStatCopies, this), []() {
      return Duration(1_s);
    });
  XLOGF(INFO, "MetaClient started");
}

void MetaClientImpl::stop() {
  if (bgRunner_) {
    folly::coro::blockingWait(bgRunner_->stopAll());

    try {
      folly::coro::blockingWait(finalFlushAtime());
    } catch (const std::exception &e) {
      XLOGF(WARN, "MetaClient final atime flush failed: {}", e.what());
    }

    bgRunner_.reset();
  }
  if (bgCloser_) {
    bgCloser_->stopAndJoin();
    bgCloser_.reset();
  }

  if (netClient_) {
    netClient_->stopAndJoin();
  }

  {
    std::lock_guard lock(exclusiveWritesMutex_);
    exclusiveWrites_.clear();
  }
  XLOGF(INFO, "MetaClient stopped");
}

void MetaClientImpl::enqueueCloseTask(CloseTask task, std::optional<Duration> initialDelay) {
  XLOGF(INFO, "MetaClient enqueue close task {}.", task.describe());
  auto now = SteadyClock::now();
  auto deadline = now + initialDelay.value_or(task.backoff);
  bgCloseTasks_.lock()->emplace(deadline, std::move(task));
}

CoTask<void> MetaClientImpl::scanCloseTask() {
  ASSERT_NO_REQUEST_CONTEXT();
  XLOGF(DBG, "MetaClient scan background close tasks, count {}.", bgCloseTasks_.lock()->size());
  auto now = SteadyClock::now();

  // handle prune session batches
  auto sessions = batchPrune_.lock()->take(config_.background_closer().prune_session_batch_count(),
                                           config_.background_closer().prune_session_batch_interval());
  if (!sessions.empty()) {
    CloseTask task{PruneSessionReq(clientId_, std::move(sessions)), config_.background_closer().retry_first_wait()};
    enqueueCloseTask(std::move(task), config_.background_closer().prune_session_delay());
  }

  // handle retry tasks
  while (true) {
    auto guard = bgCloseTasks_.lock();
    if (guard->empty()) {
      break;
    }
    auto iter = guard->begin();
    auto deadline = iter->first;
    if (deadline > now) {
      break;
    }
    XLOGF(INFO, "MetaClient find background close task");
    auto task = std::move(iter->second);
    guard->erase(iter);
    guard.unlock();

    co_await bgCloser_->enqueue(std::move(task));
  }
}

CoTask<void> MetaClientImpl::runCloseTask(CloseTask task) {
  ASSERT_NO_REQUEST_CONTEXT();
  XLOGF(INFO, "MetaClient run close task {}", task.describe());

  bool needRetry = false;
  Result<Void> result = Void{};
  XLOGF_IF(FATAL, task.req.valueless_by_exception(), "Req is valueless");
  if (std::holds_alternative<CloseReq>(task.req)) {
    result = (co_await tryClose(std::get<CloseReq>(task.req), needRetry)).then(RETURN_VOID);
  } else if (std::holds_alternative<PruneSessionReq>(task.req)) {
    result = (co_await tryPrune(std::get<PruneSessionReq>(task.req), needRetry)).then(RETURN_VOID);
  }

  if (result.hasError()) {
    XLOGF(ERR, "MetaClient failed to run close task {}, retry {}", task.describe(), needRetry);
    if (needRetry) {
      auto max = config_.background_closer().retry_max_wait();
      auto next = Duration(task.backoff * 2);
      task.backoff = std::min(next, max);
      enqueueCloseTask(std::move(task));
    }
  } else {
    assert(!needRetry);
    XLOGF(DBG, "MetaClient finished close task {}", task.describe());
  }

  co_return;
}

CoTryTask<JsonRsp> MetaClientImpl::jsonRequest(const UserInfo &user,
                                               std::string payload,
                                               bool readonly,
                                               uint64_t maxResponseSize,
                                               std::optional<InodeId> inode) {
  JsonReq req(user, std::move(payload), readonly);
  req.maxResponseSize = maxResponseSize;
  req.inode = inode;
  auto result = co_await retry(&IMetaServiceStub::jsonRequest, req);
  CO_RETURN_ON_ERROR(result);
  if (result->payload.size() > maxResponseSize) {
    co_return makeError(MetaCode::kFileTooLarge, "JSON response exceeds channel limit");
  }
  co_return std::move(*result);
}

CoTryTask<MetaClientImpl::ServerNode> MetaClientImpl::getServerNode(std::optional<InodeId> inode,
                                                                    std::set<flat::NodeId> skipNodes) {
  RECORD_LATENCY(getServerLatency);
  if (!mgmtd_) {
    co_return MetaClientImpl::ServerNode({flat::NodeId(0), net::Address(), "mock"}, factory_->create(net::Address()));
  } else {
    {
      auto errors = errNodes_.rlock();
      skipNodes.insert(errors->begin(), errors->end());
    }
    auto node = serverSelection_.load()->select(skipNodes, config_.inode_routing() ? inode : std::nullopt);
    CO_RETURN_ON_ERROR(node);
    auto stub = factory_->create(node->addresses, node->nodeId, node->hostname);
    co_return MetaClientImpl::ServerNode(std::move(*node), std::move(stub));
  }
}

CoTask<void> MetaClientImpl::checkServers() {
  ASSERT_NO_REQUEST_CONTEXT();

  auto check = [&](ServerSelectionStrategy::NodeInfo node) -> CoTask<void> {
    auto stub = factory_->create(node.addresses, node.nodeId, node.hostname);
    auto options = net::UserRequestOptions();
    options.timeout = config_.retry_default().rpc_timeout();
    options.sendRetryTimes = config_.retry_default().retry_send();
    auto timestamp = serde::Timestamp();
    TestRpcReq req;
    auto result = co_await (stub)->testRpc(req, options, &timestamp);
    RECORD_TIMESATAMP("testRpc", result, timestamp);
    if (result.hasError()) {
      XLOGF(WARN, "MetaClient check node {} failed, error {}", node.nodeId, result);
    } else {
      XLOGF(INFO, "MetaClient check node {} success.", node.nodeId);
      errNodes_.wlock()->erase(node.nodeId);
    }
  };

  std::vector<folly::SemiFuture<Void>> tasks;
  auto guard = errNodes_.wlock();
  auto iter = guard->begin();
  while (iter != guard->end()) {
    auto nodeId = *iter;
    auto node = serverSelection_.load()->get(nodeId);
    if (!node.has_value()) {
      XLOGF(INFO, "Node {} not found", nodeId);
      iter = guard->erase(iter);
    } else {
      tasks.push_back(
          folly::coro::co_invoke(check, *node).scheduleOn(co_await folly::coro::co_current_executor).start());
      iter++;
    }
  }
  guard.unlock();

  co_await folly::coro::collectAllRange(std::move(tasks));
}

template <typename Req>
static std::string reqDescribe(const Req &req) {
  if constexpr (std::is_same_v<Req, StatReq> || std::is_same_v<Req, OpenReq>) {
    return fmt::format("{{'path':{}, flags:'0x{:x}'}}", req.path, req.flags.toUnderType());
  } else {
    return fmt::format("{}", req);
  }
}

static std::string rspDescribe(const Status &status) {
  switch (status.code()) {
    case MetaCode::kNotFound:
      return fmt::format("{}", Status(MetaCode::kNotFound));
    default:
      return fmt::format("{}", status);
  }
}

template <typename Rsp>
CoTryTask<Void> MetaClientImpl::waitRoutingInfo(const Rsp &rsp, const RetryConfig &retryConfig) {
  auto begin = SteadyClock::now();
  auto waitTime = retryConfig.retry_total_time() / 2;
  while (true) {
    auto routingInfo = mgmtd_->getRoutingInfo()->raw();
    if (RoutingInfoChecker::checkRoutingInfo(rsp, *routingInfo)) {
      co_return Void{};
    }

    if (begin + waitTime < SteadyClock::now()) {
      XLOGF(ERR, "routing info not ready, rsp {}", rsp);
      co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
    }

    XLOGF(WARN, "wait new routing Info, rsp {}", rsp);
    co_await folly::coro::sleep(std::chrono::seconds(1));
  }
}

template <typename Func, typename Req>
auto MetaClientImpl::retry(Func &&func, Req &&req, RetryConfig retryConfig, std::function<void(const Status &)> onError)
    -> std::invoke_result_t<Func, Stub::IStub, Req &&, const net::UserRequestOptions &, serde::Timestamp *> {
  auto result = co_await retryImpl(func, req, retryConfig, onError);
  if (result.hasError() && result.error().code() == StatusCode::kOK) {
    XLOGF(DFATAL, "Has error but error code is kOK, {}, {}", reqDescribe(req), rspDescribe(result.error()));
    result = makeError(MetaCode::kFoundBug);
  }
  using Rsp = std::decay_t<decltype(result.value())>;
  if constexpr (std::is_same_v<Rsp, SyncRsp> || std::is_same_v<Rsp, CloseRsp> || std::is_same_v<Rsp, SetAttrRsp>) {
    if (result.hasValue()) keepLabeledCopies(result->stat, result->version);
  }
  co_return result;
}

template <typename Func, typename Req>
auto MetaClientImpl::retryImpl(Func &func,
                               Req &req,
                               RetryConfig &retryConfig,
                               std::function<void(const Status &)> &onError)
    -> std::invoke_result_t<Func, Stub::IStub, Req &&, const net::UserRequestOptions &, serde::Timestamp *> {
  req.client = clientId_;
  req.clientFeatures = kSupportedClientFeatures;
  CHECK_REQUEST(req);

  // auto reqInfo = RequestInfo::get();
  auto opName = MetaSerde<>::getRpcName(req);
  ExponentialBackoffRetry backoff(retryConfig.retry_init_wait().asMs(),
                                  retryConfig.retry_max_wait().asMs(),
                                  retryConfig.retry_total_time().asMs());
  auto options = net::UserRequestOptions();
  options.timeout = retryConfig.rpc_timeout();

  OperationRecorder::Guard record(OperationRecorder::client(), opName, req.user.uid);
  std::optional<ServerNode> server;
  std::set<flat::NodeId> unreadyNodes;

  auto getServer = [&]() -> CoTryTask<void> {
    if (server.has_value()) {
      co_return Void{};
    }
    std::optional<InodeId> inode;
    if constexpr (std::is_same_v<Req, SyncReq> || std::is_same_v<Req, CloseReq> || std::is_same_v<Req, JsonReq>) {
      inode = req.inode;
    } else if constexpr (std::is_same_v<Req, SetAttrReq> || std::is_same_v<Req, CreateReq> ||
                         std::is_same_v<Req, StatReq> || std::is_same_v<Req, ListReq>) {
      // By the inode, or the parent of a single name: what the server cache keys
      // on. A longer path would send every such request to the root's owner.
      constexpr bool read = std::is_same_v<Req, StatReq> || std::is_same_v<Req, ListReq>;
      if ((!read || config_.inode_routing_reads()) && (!req.path.path || !req.path.path->has_parent_path())) {
        inode = req.path.parent;
      }
    }
    auto result = co_await getServerNode(inode, unreadyNodes);
    if (!result.hasError()) {
      server.emplace(std::move(*result));
      co_return Void{};
    }
    auto waitTime = backoff.getWaitTime();
    XLOGF(ERR,
          "Op {} get server failed, req {}, error {}, retried {}, wait {}",
          opName,
          req,
          result.error(),
          record.retry(),
          waitTime);
    if (waitTime.count() == 0) {
      CO_RETURN_ERROR(result);
    }
    co_await folly::coro::sleep(waitTime);
    co_return Void{};
  };

  if constexpr (requires { req.flags; }) {
    if constexpr (std::is_same_v<decltype(req.flags), OpenFlags>) {
      req.flags = oflags_to_x86(req.flags);
    }
  }

  while (true) {
    CO_RETURN_ON_ERROR(co_await getServer());
    if (!server.has_value()) {
      continue;
    }

    Status error(MetaCode::kFoundBug);
    {
      SemaphoreGuard concurrentReq(concurrentReqSemaphore_);
      co_await concurrentReq.coWait();

      // if (reqInfo && reqInfo->canceled()) {
      //   XLOGF(WARN, "Op {}{} canceled by client {}", opName, req, reqInfo->describe());
      //   record.finish(Status(MetaCode::kRequestCanceled));
      //   co_return makeError(MetaCode::kRequestCanceled, "req canceled");
      // }

      serde::Timestamp timestamp;
      auto result = co_await (server->stub.get()->*func)(std::forward<Req>(req), options, &timestamp);
      RECORD_TIMESATAMP(opName, result, timestamp);
      if constexpr (std::is_same_v<Req, JsonReq> || std::is_same_v<Req, ReportReadSessionsReq>) {
        // Older Meta servers lack this extension; that is not a node failure.
        if (result.hasError() && result.error().code() == RPCCode::kInvalidMethodID) {
          result = makeError(StatusCode::kNotSupported, fmt::format("meta server does not support {}", opName));
        }
      }
      if (ErrorHandling::success(result)) {
        // success
        record.finish(result);
        errNodes_.wlock()->erase(server->node.nodeId);
        if (result.hasError() && config_.log_expected_errors()) {
          XLOGF(INFO, "Op {}{}, result {}", opName, reqDescribe(req), rspDescribe(result.error()));
        } else {
          XLOGF(DBG, "Op {}{}, result {}", opName, req, result);
        }

        if (result.hasValue()) {
          CO_RETURN_ON_ERROR(co_await waitRoutingInfo(*result, retryConfig));
        }

        co_return result;
      }
      XLOGF_IF(FATAL, !result.hasError(), "Result is ok");
      error = std::move(result.error());
    }
    if (onError) {
      onError(error);
    }

    // retry
    auto waitTime = backoff.getWaitTime();
    switch (error.code()) {
      // retry fast
      case RPCCode::kRequestRefused:
        reqRejected.addSample(1, {{monitor::TagKey::kTag, fmt::format("{}", server->node.nodeId.toUnderType())}});
      case RPCCode::kSendFailed:
      case MetaCode::kBusy:
        waitTime = std::min(retryConfig.retry_init_wait(), retryConfig.retry_fast());
        break;
      // retry default
      default:
        break;
    }
    auto retryable = ErrorHandling::retryable(error);
    auto serverNode = server->node;
    bool failover = false;
    if (ErrorHandling::serverError(error)) {
      serverError.addSample(1, {{monitor::TagKey::kTag, fmt::format("{}", server->node.nodeId.toUnderType())}});
      failover = (++server->failure) >= retryConfig.max_failures_before_failover();
    }
    XLOGF(ERR,
          "Op {} failed on {}, req {}, error {}, retryable {}, failover {}, retried {}, elapsed {}",
          opName,
          server->node,
          req,
          error,
          retryable,
          failover,
          record.retry(),
          backoff.getElapsedTime());
    if (failover) {
      errNodes_.wlock()->insert(server->node.nodeId);
      server = std::nullopt;
    }
    if constexpr (std::is_same_v<Req, ReportReadSessionsReq>) {
      if (error.code() == MetaCode::kReadSessionNotReady) {
        // Try another report destination without changing ordinary metadata routing.
        unreadyNodes.insert(serverNode.nodeId);
        server.reset();
      }
    }
    if (!retryable) {
      // can't retry
      record.finish(error);
      co_return makeError(std::move(error));
    }
    if (waitTime.count() == 0 || backoff.getElapsedTime() > retryConfig.retry_total_time().asMs()) {
      XLOGF(CRITICAL, "Op {}{} failed {}, retry timeout", opName, req, error);
      record.finish(error);
      co_return makeError(std::move(error));
    }

    co_await folly::coro::sleep(waitTime);
    record.retry()++;
  }
}

void MetaClientImpl::rememberWriteOpen(const Inode &inode, SessionId session) {
  if (!config_.enable_exclusive_token() || !inode.isFile()) return;
  // After a writable open, a credential in the returned inode belongs to its session.
  const auto &token = inode.asFile().exclusiveWriteToken;
  std::lock_guard lock(exclusiveWritesMutex_);
  if (token) {
    exclusiveWrites_.insert_or_assign(inode.id, ExclusiveWriteState{session, *token});
  } else {
    exclusiveWrites_.erase(inode.id);
  }
}

void MetaClientImpl::attachExclusiveWrite(InodeId inode, std::optional<Uuid> &token) {
  if (!config_.enable_exclusive_token() || token) return;
  std::lock_guard lock(exclusiveWritesMutex_);
  if (auto it = exclusiveWrites_.find(inode); it != exclusiveWrites_.end()) {
    token = it->second.token;
  }
}

void MetaClientImpl::forgetExclusiveWrite(SessionId session) {
  std::lock_guard lock(exclusiveWritesMutex_);
  std::erase_if(exclusiveWrites_, [&](const auto &entry) { return entry.second.session == session; });
}

CoTryTask<void> MetaClientImpl::resolveLazyEof(const UserInfo &user, Inode &inode) {
  if (!lazyEofPending(inode)) co_return Void{};
  auto record = lazyEofResolve.record();
  auto failed = [&](const Status &error) {
    record.reportWithCode(error.code());
    XLOGF(WARN,
          "MetaClient lazy EOF resolution failed for inode {}, anchor {}: {}",
          inode.id,
          inode.asFile().length,
          error);
    return makeError(error);
  };
  if (!storage_ || !mgmtd_) {
    co_return failed(Status(StatusCode::kNotSupported, "lazy EOF requires a storage-enabled metadata client"));
  }
  auto routing = mgmtd_->getRoutingInfo();
  if (!routing || !routing->raw()) {
    co_return failed(Status(MgmtdClientCode::kRoutingInfoNotReady));
  }
  auto rawRouting = routing->raw();
  FileOperation op(*storage_, *rawRouting, user, inode, recorder);
  auto length = co_await op.queryTailChunkLength();
  if (!length) co_return failed(length.error());
  record.reportWithCode(StatusCode::kOK);
  auto &file = inode.asFile();
  file.length = file.layout.tailChunk(file.length) * file.layout.chunkSize.u64() + length->value_or(0);
  co_return Void{};
}

CoTask<std::vector<Result<Void>>> MetaClientImpl::resolveLazyEof(const UserInfo &user,
                                                                 const std::vector<Inode *> &inodes) {
  std::vector<CoTryTask<void>> tasks;
  tasks.reserve(inodes.size());
  for (auto *inode : inodes) tasks.push_back(resolveLazyEof(user, *inode));
  co_return co_await folly::coro::collectAllWindowed(std::move(tasks), 64);
}

CoTryTask<void> MetaClientImpl::updateLayout(Layout &layout) {
  if (layout.empty() || !std::holds_alternative<Layout::ChainList>(layout.chains) || layout.tableId == 0 ||
      layout.tableVersion != 0) {
    XLOGF(INFO, "Don't need update layout {}", layout);
    co_return Void{};
  }

  auto routing = mgmtd_->getRoutingInfo();
  if (!routing) {
    XLOGF(ERR, "Routing info not ready");
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  }
  auto table = routing->raw()->getChainTable(layout.tableId);
  if (!table) {
    XLOGF(ERR, "Can't find chain table {}", layout.tableId);
    co_return makeError(MetaCode::kInvalidFileLayout);
  }
  layout.tableVersion = table->chainTableVersion;
  XLOGF(INFO, "Update layout {}", layout);

  if (auto valid = layout.valid(true); valid.hasError()) {
    XLOGF(ERR, "Layout is not valid {}, error {}", layout, valid.error());
    CO_RETURN_ERROR(valid);
  }

  co_return Void{};
}

CoTryTask<UserInfo> MetaClientImpl::authenticate(const UserInfo &userInfo) {
  auto req = AuthReq(userInfo);
  co_return (co_await retry(&IMetaServiceStub::authenticate, req)).then(EXTRACT(user));
}

CoTryTask<Inode> MetaClientImpl::stat(const flat::UserInfo &userInfo,
                                      meta::InodeId inodeId,
                                      const std::optional<Path> &path,
                                      bool followLastSymlink) {
  auto req = StatReq(userInfo,
                     PathAt(inodeId, path),
                     followLastSymlink ? AtFlags(AT_SYMLINK_FOLLOW) : AtFlags(AT_SYMLINK_NOFOLLOW));
  if (config_.coalesce_stat()) {
    // Ordinary callback, not a coroutine lambda: the member coroutine owns its request.
    co_return co_await statCoalescer_.stat(std::move(req),
                                           [this](StatReq &request) { return statUncoalesced(std::move(request)); });
  }
  co_return co_await statUncoalesced(std::move(req));
}

namespace {
// Conditional stat items while the version cache is enabled: the copy sent was
// current ("hit"), the copy sent was replaced ("stale"), or no copy was held
// ("none"). Paths and symlink-following lookups are not counted.
monitor::CountRecorder copyHit("meta_client.stat_version_cache", monitor::TagSet{{monitor::TagKey::kTag, "hit"}});
monitor::CountRecorder copyStale("meta_client.stat_version_cache", monitor::TagSet{{monitor::TagKey::kTag, "stale"}});
monitor::CountRecorder copyNone("meta_client.stat_version_cache", monitor::TagSet{{monitor::TagKey::kTag, "none"}});

void recordCopies(size_t hit, size_t stale, size_t none) {
  if (hit) copyHit.addSample(hit);
  if (stale) copyStale.addSample(stale);
  if (none) copyNone.addSample(none);
}

// The single ordinary name `path` addresses under its parent, if any: the
// only form whose directory entry a client copy can describe.
std::optional<std::string_view> singleName(const PathAt &path) {
  if (!path.path) return std::nullopt;
  std::string_view name = path.path->native();
  if (name.empty() || name == "." || name == ".." || name.find('/') != std::string_view::npos) return std::nullopt;
  return name;
}

// The single name of a lookup that Meta can answer conditionally, if any.
std::optional<std::string_view> lookupName(const StatReq &request) {
  if (request.flags.followLastSymlink()) return std::nullopt;
  return singleName(request.path);
}
}  // namespace

CoTryTask<Inode> MetaClientImpl::statUncoalesced(StatReq request) {
  auto &cache = statVersionCache_;
  const bool useCopies = cache.enabled() && config_.stat_version_cache_enable();
  const bool fill = useCopies && config_.stat_version_cache_fill_stat();
  // Meta labels only a getattr or a single-name lookup, never following a symlink.
  const auto name = useCopies ? lookupName(request) : std::nullopt;
  const bool getattr = useCopies && !request.path.path && !request.flags.followLastSymlink();
  ValueCache::Handle copy;
  std::optional<StatVersionCache::Entry> entry;
  if (getattr) {
    copy = cache.inode(request.path.parent);
    if (copy) request.cachedVersion = copy->readVersion();
  } else if (name) {
    entry = cache.entry(request.path.parent, *name);
    if (entry) copy = cache.inode(entry->id);
    if (copy) {
      request.cachedEntryVersion = entry->version;
      request.cachedVersion = copy->readVersion();
      request.cachedInodeId = entry->id;
    }
  }

  auto rsp = co_await retry(&IMetaServiceStub::stat, request);
  if (rsp.hasError() && rsp.error().code() == MetaCode::kNotFound) {
    if (name) cache.eraseEntry(request.path.parent, *name);
    if (getattr) cache.eraseInode(request.path.parent);
  }
  CO_RETURN_ON_ERROR(rsp);
  // A copy is used only when the reply echoes every version the request sent.
  const bool unchanged = rsp->stat.id == InodeId::unchanged();
  if (unchanged && (!copy || rsp->version != request.cachedVersion || rsp->entryVersion != request.cachedEntryVersion))
    co_return makeError(StatusCode::kDataCorruption, "unexpected not-modified stat reply");
  // Only the shapes Meta labels update copies: an unlabeled reply to another
  // shape says nothing about a copy and must not drop it.
  const bool labeledShape = getattr || name;
  if (labeledShape) recordCopies(unchanged, copy && !unchanged, !copy);
  if (unchanged) {
    auto decoded = StatVersionCache::decode(entry ? entry->id : request.path.parent, *copy);
    CO_RETURN_ON_ERROR(decoded);
    rsp->stat = std::move(*decoded);
  } else if (labeledShape && (fill || (copy && rsp->stat.id == (entry ? entry->id : request.path.parent)))) {
    cache.putInode(rsp->stat, rsp->version);  // without fill, only replace the copy sent
  }
  auto &inode = rsp->stat;
  // "Not modified" confirms both copies as they are: nothing to store.
  if (name && !unchanged && (fill || entry)) cache.putEntry(request.path.parent, *name, inode.id, rsp->entryVersion);
  if (lazyEofPending(inode)) CO_RETURN_ON_ERROR(co_await resolveLazyEof(request.user, inode));
  co_return std::move(inode);
}

// While stat_version_cache_enable is off, frees the copies off the request
// path: small batches, yielding between them, until the cache is empty or the
// switch is turned back on.
CoTask<void> MetaClientImpl::releaseStatCopies() {
  constexpr size_t kBatch = 1024;
  while (!config_.stat_version_cache_enable() && statVersionCache_.release(kBatch))
    co_await folly::coro::co_reschedule_on_current_executor;
}

void MetaClientImpl::keepLabeledCopies(const Inode &inode,
                                       uint64_t version,
                                       const PathAt *path,
                                       uint64_t entryVersion) {
  if (!config_.stat_version_cache_enable()) return;
  if (version) statVersionCache_.putInode(inode, version);
  // A multi-component path names no entry a lookup could ask about, whatever
  // Meta labeled.
  auto name = path && entryVersion ? singleName(*path) : std::nullopt;
  if (name) statVersionCache_.putEntry(path->parent, *name, inode.id, entryVersion);
}

CoTryTask<std::vector<std::optional<Inode>>> MetaClientImpl::batchStat(const UserInfo &userInfo,
                                                                       std::vector<InodeId> inodeIds) {
  auto req = BatchStatReq(userInfo, std::move(inodeIds));
  const auto count = req.inodeIds.size();
  auto &cache = statVersionCache_;
  const bool useCopies = cache.enabled() && config_.stat_version_cache_enable();
  const bool fill = useCopies && config_.stat_version_cache_fill_batch_stat();
  std::vector<ValueCache::Handle> copies(useCopies ? count : 0);
  for (size_t i = 0; i < copies.size(); ++i) {
    copies[i] = cache.inode(req.inodeIds[i]);
    if (!copies[i]) continue;
    if (req.cachedVersions.empty()) req.cachedVersions.resize(count, 0);
    req.cachedVersions[i] = copies[i]->readVersion();
  }
  auto full = co_await retry(&IMetaServiceStub::batchStat, req);
  if (full && full->inodes.size() == count) {
    auto &inodes = full->inodes;
    const bool labeled = full->versions.size() == count;
    size_t hit = 0, stale = 0;
    for (size_t i = 0; i < count; ++i) {
      // A copy is current when its inode is left out and its version echoed;
      // a request names a version only for a copy it holds.
      if (labeled && !inodes[i] && req.cachedVersions.size() == count && req.cachedVersions[i] &&
          full->versions[i] == req.cachedVersions[i]) {
        auto decoded = StatVersionCache::decode(req.inodeIds[i], *copies[i]);
        CO_RETURN_ON_ERROR(decoded);
        inodes[i] = std::move(*decoded);
        ++hit;
        continue;
      }
      const bool held = i < copies.size() && copies[i];
      stale += held;
      if (inodes[i] && (fill || held))
        cache.putInode(*inodes[i], labeled ? full->versions[i] : 0);
      else if (held)
        cache.eraseInode(req.inodeIds[i]);  // missing or hidden, as kNotFound for a stat
    }
    if (!copies.empty()) recordCopies(hit, stale, count - hit - stale);
  }
  auto rsp = std::move(full).then(EXTRACT(inodes));
  if (!rsp.hasError()) {
    XLOGF_IF(DFATAL, rsp->size() != req.inodeIds.size(), "{} != {}", rsp->size(), req.inodeIds.size());
    std::vector<Inode *> lazy;
    for (auto &inode : *rsp) {
      if (inode && lazyEofPending(*inode)) lazy.push_back(&*inode);
    }
    if (!lazy.empty()) {
      // No per-entry error channel: an unverified length must not be returned.
      for (auto &resolved : co_await resolveLazyEof(userInfo, lazy)) CO_RETURN_ON_ERROR(resolved);
    }
    co_return rsp;
  }
  if (rsp.error().code() != RPCCode::kInvalidMethodID) {
    co_return rsp;
  }
  XLOGF(ERR, "batchStat get kInvalidMethodID, need update Meta Server.");
  std::vector<std::optional<Inode>> inodes;
  inodes.reserve(req.inodeIds.size());
  for (auto &inodeId : req.inodeIds) {
    auto rsp = co_await stat(userInfo, inodeId, std::nullopt, false);
    if (rsp.hasError() && rsp.error().code() == MetaCode::kNotFound) {
      inodes.push_back(std::nullopt);
      continue;
    }
    CO_RETURN_ON_ERROR(rsp);
    inodes.push_back(std::move(*rsp));
  }
  co_return inodes;
}

CoTryTask<std::vector<Result<Inode>>> MetaClientImpl::batchStatByPath(const UserInfo &userInfo,
                                                                      std::vector<PathAt> paths,
                                                                      bool followLastSymlink) {
  auto req = BatchStatByPathReq(userInfo,
                                std::move(paths),
                                followLastSymlink ? AtFlags(AT_SYMLINK_FOLLOW) : AtFlags(AT_SYMLINK_NOFOLLOW));
  auto rsp = (co_await retry(&IMetaServiceStub::batchStatByPath, req)).then(EXTRACT(inodes));
  if (!rsp.hasError()) {
    XLOGF_IF(DFATAL, rsp->size() != req.paths.size(), "{} != {}", rsp->size(), req.paths.size());
    std::vector<Inode *> lazy;
    std::vector<size_t> entries;
    for (size_t i = 0; i < rsp->size(); ++i) {
      auto &inode = (*rsp)[i];
      if (inode && lazyEofPending(*inode)) {
        lazy.push_back(&*inode);
        entries.push_back(i);
      }
    }
    if (!lazy.empty()) {
      auto resolved = co_await resolveLazyEof(userInfo, lazy);
      for (size_t i = 0; i < resolved.size(); ++i) {
        if (resolved[i].hasError()) (*rsp)[entries[i]] = makeError(std::move(resolved[i].error()));
      }
    }
    co_return rsp;
  }
  if (rsp.error().code() != RPCCode::kInvalidMethodID) {
    co_return rsp;
  }
  XLOGF(ERR, "batchStatByPath get kInvalidMethodID, need update Meta Server.");
  std::vector<Result<Inode>> inodes;
  inodes.reserve(req.paths.size());
  for (auto &path : req.paths) {
    auto rsp = co_await stat(userInfo, path.parent, path.path, followLastSymlink);
    if (!ErrorHandling::success(rsp)) {
      CO_RETURN_ERROR(rsp);
    }
    inodes.push_back(std::move(rsp));
  }
  co_return inodes;
}

CoTryTask<StatFsRsp> MetaClientImpl::statFs(const UserInfo &userInfo) {
  auto req = StatFsReq(userInfo);
  co_return co_await retry(&IMetaServiceStub::statFs, req);
}

CoTryTask<Path> MetaClientImpl::getRealPath(const UserInfo &userInfo,
                                            InodeId parent,
                                            const std::optional<Path> &path,
                                            bool absolute) {
  auto req = GetRealPathReq(userInfo, PathAt(parent, path), absolute);
  co_return (co_await retry(&IMetaServiceStub::getRealPath, req)).then(EXTRACT(path));
}

CoTryTask<Inode> MetaClientImpl::openCreate(auto func,
                                            auto req,
                                            bool *dataMayHaveChanged,
                                            std::optional<InodeId> *possiblyModifiedInode,
                                            bool ownsSession,
                                            OpenResult *deferredOpen,
                                            bool *sessionNeedsPrune,
                                            bool resolveEof) {
  req.dynStripe &= config_.dynamic_stripe();
  bool localChanged = false;
  auto &changed = dataMayHaveChanged ? *dataMayHaveChanged : localChanged;
  changed = false;

  bool needPrune = false;
  if (sessionNeedsPrune) *sessionNeedsPrune = false;
  auto onError = [&](const Status &error) {
    if (ErrorHandling::needPruneSession(error)) {
      needPrune = true;
      if (sessionNeedsPrune) *sessionNeedsPrune = true;
    }
  };
  auto retryConfig = config_.retry_default().clone();
  auto result = co_await retry(func, req, retryConfig, onError);
  if (result.hasError() && needPrune && ownsSession && req.session.has_value()) {
    co_await pruneSession(req.session->session);
  }
  CO_RETURN_ON_ERROR(result);
  // Kept before any client-side change (lazy EOF resolution, O_TRUNC).
  keepLabeledCopies(result->stat, result->version, &req.path, result->entryVersion);
  if (req.session && req.flags.accessType() != AccessType::READ) {
    rememberWriteOpen(result->stat, req.session->session);
  }
  // O_TRUNC operates on chunk ranges and needs no old EOF, and openV2 callers do not
  // use the returned length. Other opens must publish a precise client length. If
  // probing fails, release the session owned by this call.
  if (resolveEof && !result->needTruncate && lazyEofPending(result->stat)) {
    auto resolved = co_await resolveLazyEof(req.user, result->stat);
    if (resolved.hasError()) {
      if (ownsSession && req.session) {
        auto closed = co_await close(req.user, result->stat.id, req.session->session, false, false);
        if (closed.hasError()) {
          XLOGF(WARN, "Failed to close {} after EOF resolution failed: {}", result->stat.id, closed.error());
          // Retryable failures are already owned by the background closer.
          if (!ErrorHandling::retryable(closed.error())) co_await pruneSession(req.session->session);
        }
      }
      CO_RETURN_ERROR(resolved);
    }
  }

  // New files need no truncate. Existing-file O_TRUNC is completed by the client
  // when the open/create response requests it.
  if (result->needTruncate && !req.flags.contains(O_TRUNC)) {
    XLOGF(DFATAL, "req {}, O_TRUNC not set", req);
    co_return makeError(MetaCode::kFoundBug, "O_TRUNC not set, but need truncate");
  }
  if (deferredOpen) {
    deferredOpen->needTruncate = result->needTruncate;
    deferredOpen->exclusiveWriteToken = result->exclusiveWriteToken;
    co_return std::move(result->stat);
  }
  if (result->needTruncate) {
    XLOGF(INFO, "truncate {} because O_TRUNC", result->stat.id);
    auto truncateResult = co_await truncateImpl(req.user, result->stat, 0, &changed, result->exclusiveWriteToken);
    if (truncateResult.hasError()) {
      if (possiblyModifiedInode && changed) {
        // A cleanup close can succeed without advancing truncateVer. The caller
        // must still discard hints for the inode whose data may have changed.
        *possiblyModifiedInode = result->stat.id;
      }
      if (ownsSession) {
        co_await close(req.user,
                       result->stat.id,
                       req.session.has_value() ? std::optional(req.session->session) : std::nullopt,
                       false,
                       changed);
      }
      CO_RETURN_ERROR(truncateResult);
    }
    co_return std::move(truncateResult);
  }
  co_return std::move(result->stat);
}

// The coroutine mutex protects session/reference changes and the first open RPC.
// Reused opens reserve a reference before releasing it; all close/sync RPCs run unlocked.
// The table mutex only protects lookup/removal; it is never held across a suspension.
struct SharedWriteLeaseState {
  explicit SharedWriteLeaseState(InodeId id, bool sessionless = false)
      : inode(id),
        sessionless(sessionless) {}
  InodeId inode;
  // A sessionless open's own state: never shared, never in sharedLeases_, no session.
  const bool sessionless;
  folly::coro::Mutex mutex;
  std::optional<SessionId> session{};
  bool needPrune = false;  // protected by mutex; retained across successful retries
  size_t references = 0;   // protected by mutex, includes in-flight reused opens
  size_t operations = 0;   // protected by sharedLeasesMutex_, includes mutex waiters
};

std::shared_ptr<SharedWriteLeaseState> MetaClientImpl::sharedLeaseState(InodeId inode) {
  std::lock_guard lock(sharedLeasesMutex_);
  auto &state = sharedLeases_[inode];
  if (!state) state = std::make_shared<SharedWriteLeaseState>(inode);
  ++state->operations;
  return state;
}

void MetaClientImpl::releaseSharedLeaseState(const std::shared_ptr<SharedWriteLeaseState> &state) {
  // The caller still holds state->mutex, including when inspecting references below.
  std::lock_guard lock(sharedLeasesMutex_);
  assert(state->operations);
  if (--state->operations == 0 && state->references == 0) {
    auto it = sharedLeases_.find(state->inode);
    // Independent and older groups must not erase a different group's entry.
    if (it != sharedLeases_.end() && it->second == state) sharedLeases_.erase(it);
  }
}

std::unique_ptr<WriteLease> MetaClientImpl::sessionlessLease(InodeId inode) {
  return std::unique_ptr<WriteLease>(new WriteLease(this, std::make_shared<SharedWriteLeaseState>(inode, true)));
}

CoTryTask<OpenResult> MetaClientImpl::openV2(const UserInfo &userInfo, InodeId inodeId, int flags, bool sessionless) {
  CHECK_READONLY();
  if ((flags & O_ACCMODE) != O_WRONLY && (flags & O_ACCMODE) != O_RDWR) {
    co_return makeError(StatusCode::kInvalidArg, "openV2 requires write access");
  }
  if (sessionless) {
    OpenResult opened;
    auto req = OpenReq(userInfo, PathAt(inodeId), std::nullopt, flags, dynStripe_ && config_.dynamic_stripe());
    auto result = co_await openCreate(&IMetaServiceStub::open, req, nullptr, nullptr, false, &opened, nullptr, false);
    CO_RETURN_ON_ERROR(result);
    co_return OpenResult{std::move(*result),
                         sessionlessLease(inodeId),
                         opened.needTruncate,
                         opened.exclusiveWriteToken};
  }

  auto state = sharedLeaseState(inodeId);
  OpenResult opened;
  bool needPrune = false;
  auto requestOpen = [&](SessionId session, bool ownsSession) {
    auto req = OpenReq(userInfo,
                       PathAt(inodeId),
                       SessionInfo(clientId_, session),
                       flags,
                       dynStripe_ && config_.dynamic_stripe());
    return openCreate(&IMetaServiceStub::open, req, nullptr, nullptr, ownsSession, &opened, &needPrune, false);
  };
  SessionId session;
  std::unique_ptr<WriteLease> lease;
  {
    auto lock = co_await state->mutex.co_scoped_lock();
    SCOPE_EXIT { releaseSharedLeaseState(state); };
    lease.reset(new WriteLease(this, state));
    if (!state->session) {
      session = SessionId::random();
      auto result = co_await requestOpen(session, true);
      CO_RETURN_ON_ERROR(result);
      state->session = session;
      state->needPrune = needPrune;
      ++state->references;
      co_return OpenResult{std::move(*result), std::move(lease), opened.needTruncate, opened.exclusiveWriteToken};
    }
    session = *state->session;
    // Keep the session alive until this RPC either returns a handle or rolls back.
    ++state->references;
  }

  auto result = co_await requestOpen(session, false);
  if (needPrune) {
    // Our reservation keeps this UUID live until its uncertain outcome is recorded.
    auto lock = co_await state->mutex.co_scoped_lock();
    state->needPrune = true;
  }
  if (result.hasError()) {
    lease.reset();
    auto closing = co_await releaseSharedLeaseReference(state);
    if (closing) {
      // All other handles have closed. Preserve the open error while releasing
      // the last reservation, using the normal close/background-retry path.
      auto closed = co_await close(userInfo, state->inode, closing, false, false);
      if (closed.hasError()) {
        XLOGF(WARN, "Failed to close {} after reused open failed: {}", state->inode, closed.error());
      }
    }
  }
  CO_RETURN_ON_ERROR(result);
  co_return OpenResult{std::move(*result), std::move(lease), opened.needTruncate, opened.exclusiveWriteToken};
}

CoTryTask<OpenResult> MetaClientImpl::createV2(const UserInfo &userInfo,
                                               InodeId parent,
                                               const Path &path,
                                               Permission perm,
                                               int flags,
                                               std::optional<UtcTime> clientTime,
                                               bool sessionless) {
  const bool rdonly = (flags & O_ACCMODE) == O_RDONLY;
  auto session = rdonly || sessionless ? std::optional<SessionId>() : SessionId::random();
  OpenResult opened;
  bool needPrune = false;
  auto result = co_await createImpl(userInfo,
                                    parent,
                                    path,
                                    session,
                                    perm,
                                    flags,
                                    std::nullopt,
                                    nullptr,
                                    &opened,
                                    &needPrune,
                                    clientTime);
  CO_RETURN_ON_ERROR(result);
  if (!session) {
    auto lease = rdonly ? nullptr : sessionlessLease(result->id);
    co_return OpenResult{std::move(*result), std::move(lease), opened.needTruncate, opened.exclusiveWriteToken};
  }
  auto state = std::make_shared<SharedWriteLeaseState>(result->id);
  state->session = session;
  state->needPrune = needPrune;
  state->references = 1;
  {
    std::lock_guard tableLock(sharedLeasesMutex_);
    // Seed later inode opens, but never replace or close another session.
    sharedLeases_.try_emplace(result->id, state);
  }
  co_return OpenResult{std::move(*result),
                       std::unique_ptr<WriteLease>(new WriteLease(this, state)),
                       opened.needTruncate,
                       opened.exclusiveWriteToken};
}

CoTryTask<Inode> MetaClientImpl::truncate(const UserInfo &userInfo,
                                          const Inode &inode,
                                          uint64_t length,
                                          std::optional<Uuid> exclusiveWriteToken,
                                          bool *dataMayHaveChanged,
                                          std::optional<UtcTime> mtime) {
  CHECK_READONLY();
  if (dataMayHaveChanged) *dataMayHaveChanged = false;
  CO_RETURN_ON_ERROR(checkExplicitToken(exclusiveWriteToken, length));
  co_return co_await truncateImpl(userInfo, inode, length, dataMayHaveChanged, exclusiveWriteToken, mtime);
}

// A real credential only completes the open's zero-length truncate; the zero UUID,
// the caller's claim to be the only writer, may come with any target.
Result<Void> MetaClientImpl::checkExplicitToken(const std::optional<Uuid> &token, uint64_t length) {
  if (token && *token != Uuid::zero() && length != 0) {
    return makeError(StatusCode::kInvalidArg, "an explicit exclusiveWriteToken requires zero-length truncation");
  }
  return Void{};
}

CoTask<std::optional<SessionId>> MetaClientImpl::releaseSharedLeaseReference(
    const std::shared_ptr<SharedWriteLeaseState> &state) {
  {
    std::lock_guard lock(sharedLeasesMutex_);
    ++state->operations;
  }
  std::optional<SessionId> session;
  bool needPrune = false;
  {
    auto lock = co_await state->mutex.co_scoped_lock();
    SCOPE_EXIT { releaseSharedLeaseState(state); };
    assert(state->references && state->session);
    if (--state->references) co_return std::nullopt;
    // Retire the UUID and its uncertainty together before allowing a new open.
    session = std::exchange(state->session, std::nullopt);
    needPrune = std::exchange(state->needPrune, false);
  }
  if (needPrune) co_await pruneSession(*session);
  co_return session;
}

CoTryTask<Inode> MetaClientImpl::closeV2(const UserInfo &userInfo,
                                         std::unique_ptr<WriteLease> lease,
                                         bool updateLength,
                                         std::optional<UtcTime> atime,
                                         std::optional<UtcTime> mtime,
                                         std::optional<VersionedLength> hint,
                                         bool timeNeutral) {
  if (!lease || lease->owner_ != this) co_return makeError(StatusCode::kInvalidArg, "invalid write lease");
  auto state = std::move(lease->state_);
  lease.reset();
  auto session = state->sessionless ? std::nullopt : co_await releaseSharedLeaseReference(state);
  if (session || state->sessionless) {
    co_return co_await closeImpl(userInfo,
                                 state->inode,
                                 session,
                                 updateLength,
                                 atime,
                                 mtime,
                                 hint,
                                 timeNeutral,
                                 true,
                                 state->sessionless);
  }
  // A cleanup-only intermediate close needs the raw metadata acknowledgement;
  // do not turn it into an attribute read that can fail on unavailable storage.
  if (!updateLength && !mtime) {
    co_return co_await closeImpl(userInfo, state->inode, std::nullopt, false, atime, {}, {}, false, true);
  }
  // An intermediate release publishes writes while the group's session remains open.
  co_return co_await sync(userInfo, state->inode, updateLength, atime, mtime, hint, timeNeutral);
}

CoTryTask<Inode> MetaClientImpl::create(const UserInfo &userInfo,
                                        InodeId parent,
                                        const Path &path,
                                        std::optional<SessionId> sessionId,
                                        Permission perm,
                                        int flags,
                                        std::optional<Layout> layout,
                                        std::optional<InodeId> *possiblyModifiedInode) {
  return createImpl(userInfo, parent, path, sessionId, perm, flags, std::move(layout), possiblyModifiedInode);
}

CoTryTask<Inode> MetaClientImpl::createImpl(const UserInfo &userInfo,
                                            InodeId parent,
                                            const Path &path,
                                            std::optional<SessionId> sessionId,
                                            Permission perm,
                                            int flags,
                                            std::optional<Layout> layout,
                                            std::optional<InodeId> *possiblyModifiedInode,
                                            OpenResult *deferredOpen,
                                            bool *sessionNeedsPrune,
                                            std::optional<UtcTime> clientTime) {
  CHECK_READONLY();
  if (possiblyModifiedInode) possiblyModifiedInode->reset();
  if (layout.has_value()) {
    CO_RETURN_ON_ERROR(co_await updateLayout(*layout));
  }
  auto req = CreateReq(userInfo,
                       PathAt(parent, path),
                       OPTIONAL_SESSION(sessionId),
                       flags,
                       meta::Permission(perm & ALLPERMS),
                       layout,
                       dynStripe_ && config_.dynamic_stripe(),
                       clientTime);
  co_return co_await openCreate(&IMetaServiceStub::create,
                                req,
                                nullptr,
                                possiblyModifiedInode,
                                true,
                                deferredOpen,
                                sessionNeedsPrune);
}

CoTryTask<Inode> MetaClientImpl::open(const UserInfo &userInfo,
                                      InodeId inodeId,
                                      const std::optional<Path> &path,
                                      std::optional<SessionId> sessionId,
                                      int flags,
                                      bool *dataMayHaveChanged) {
  if (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) {
    CHECK_READONLY();
  }
  if ((flags & O_ACCMODE) == O_RDONLY) sessionId = std::nullopt;
  auto req = OpenReq(userInfo,
                     PathAt(inodeId, path),
                     OPTIONAL_SESSION(sessionId),
                     flags,
                     dynStripe_ && config_.dynamic_stripe());
  co_return co_await openCreate(&IMetaServiceStub::open, req, dataMayHaveChanged);
}

CoTryTask<Inode> MetaClientImpl::close(const UserInfo &userInfo,
                                       InodeId inodeId,
                                       std::optional<SessionId> sessionId,
                                       bool read,
                                       bool written) {
  co_return co_await close(userInfo, inodeId, sessionId, written, OPTIONAL_TIME(read), OPTIONAL_TIME(written));
}

CoTryTask<Inode> MetaClientImpl::close(const UserInfo &userInfo,
                                       InodeId inodeId,
                                       std::optional<SessionId> sessionId,
                                       bool updateLength,
                                       const std::optional<UtcTime> atime,
                                       const std::optional<UtcTime> mtime,
                                       std::optional<VersionedLength> hint,
                                       bool timeNeutral) {
  co_return co_await closeImpl(userInfo, inodeId, sessionId, updateLength, atime, mtime, hint, timeNeutral, false);
}

CoTryTask<Inode> MetaClientImpl::closeImpl(const UserInfo &userInfo,
                                           InodeId inodeId,
                                           std::optional<SessionId> sessionId,
                                           bool updateLength,
                                           std::optional<UtcTime> atime,
                                           std::optional<UtcTime> mtime,
                                           std::optional<VersionedLength> hint,
                                           bool timeNeutral,
                                           bool callerRecommits,
                                           bool sessionlessWrite) {
  if (updateLength || mtime.has_value()) {
    CHECK_READONLY();
  }
  auto req = CloseReq(userInfo, inodeId, OPTIONAL_SESSION(sessionId), updateLength, atime, mtime);
  req.sessionlessWrite = sessionlessWrite;
  req.lengthHint = hint;
  req.timeNeutral = timeNeutral;
  // Echo the credential before forgetting it: closing the session revokes it,
  // whatever the outcome. Meta does not use it on close yet.
  attachExclusiveWrite(inodeId, req.exclusiveWriteToken);
  if (sessionId) forgetExclusiveWrite(*sessionId);

  auto result = (co_await retry(&IMetaServiceStub::close, req)).then(EXTRACT(stat));
  if (result.hasError() && req.session.has_value() && ErrorHandling::retryable(result.error())) {
    if (callerRecommits && (req.updateLength || req.mtime || req.lengthHint || req.timeNeutral)) {
      // The caller's later sync commits the length and write time; a background close carrying them
      // could apply after that sync or after a utimens, and advance the time once more.
      req.updateLength = false;
      req.mtime.reset();
      req.lengthHint.reset();
      req.timeNeutral = false;
      req.uuid = Uuid::random();
    }
    CloseTask task{req, config_.background_closer().retry_first_wait()};
    enqueueCloseTask(std::move(task));
  }
  // Close acknowledges metadata/session work. In particular, releasing a session
  // must not depend on storage availability; precise attributes are obtained by stat.
  co_return result;
}

CoTask<void> MetaClientImpl::pruneSession(SessionId session) {
  forgetExclusiveWrite(session);
  // file session may create on FoundationDB, prune session to avoid file session leak.
  XLOGF(INFO, "MetaClient add prune session task {}", session);
  auto sessions = batchPrune_.lock()->push(session, config_.background_closer().prune_session_batch_count());
  if (!sessions.empty()) {
    CloseTask task{PruneSessionReq(clientId_, std::move(sessions)), config_.background_closer().retry_first_wait()};
    enqueueCloseTask(std::move(task), config_.background_closer().prune_session_delay());
  }
  co_return;
}

CoTryTask<Inode> MetaClientImpl::tryClose(CloseReq req, bool &needRetry) {
  if ((req.updateLength || req.mtime.has_value()) && readonlyChecker_ && readonlyChecker_(req.user)) {
    XLOGF(INFO, "Downgrade background close {} because MetaClient entered readonly mode", req.inode);
    req.updateLength = false;
    req.mtime.reset();
    req.lengthHint.reset();
    req.timeNeutral = false;
    req.uuid = Uuid::random();
  }
  auto server = co_await getServerNode(req.inode);
  CO_RETURN_ON_ERROR(server);
  auto options = net::UserRequestOptions();
  auto timestamp = serde::Timestamp();
  options.timeout = config_.retry_default().rpc_timeout();
  auto rsp = co_await ((server->stub)->close(req, options, &timestamp));
  if (rsp.hasValue()) keepLabeledCopies(rsp->stat, rsp->version);
  auto result = std::move(rsp).then(EXTRACT(stat));
  RECORD_TIMESATAMP("close", result, timestamp);
  if (result.hasError()) {
    needRetry = req.session.has_value() && ErrorHandling::retryable(result.error());
    XLOGF(WARN, "MetaClient failed to close {}, error {}, needRetry {}", req, result.error(), needRetry);
  }
  co_return result;
}

CoTryTask<void> MetaClientImpl::tryPrune(const PruneSessionReq &req, bool &needRetry) {
  assert(!req.sessions.empty());
  auto server = co_await getServerNode();
  CO_RETURN_ON_ERROR(server);
  auto options = net::UserRequestOptions();
  auto timestamp = serde::Timestamp();
  options.timeout = config_.retry_default().rpc_timeout();
  auto result = (co_await (server->stub->pruneSession(req, options, &timestamp))).then(RETURN_VOID);
  RECORD_TIMESATAMP("prune", result, timestamp);
  if (result.hasError()) {
    needRetry = true;
    XLOGF(WARN, "MetaClient failed to prune session {}, error {}, needRetry {}", req, result.error(), needRetry);
  } else {
    for (auto session : req.sessions) {
      XLOGF(INFO, "MetaClient prune session {} success.", session);
    }
  }
  co_return result;
}

CoTryTask<Inode> MetaClientImpl::setPermission(const UserInfo &userInfo,
                                               InodeId parent,
                                               const std::optional<Path> &path,
                                               bool followLastSymlink,
                                               std::optional<Uid> uid,
                                               std::optional<Gid> gid,
                                               std::optional<Permission> perm,
                                               std::optional<IFlags> iflags) {
  CHECK_READONLY();
  auto req = SetAttrReq::setPermission(userInfo,
                                       PathAt(parent, path),
                                       followLastSymlink ? AtFlags(AT_SYMLINK_FOLLOW) : AtFlags(AT_SYMLINK_NOFOLLOW),
                                       uid,
                                       gid,
                                       perm,
                                       iflags);
  auto inode = (co_await retry(&IMetaServiceStub::setAttr, req)).then(EXTRACT(stat));
  if (inode && lazyEofPending(*inode)) CO_RETURN_ON_ERROR(co_await resolveLazyEof(userInfo, *inode));
  co_return inode;
}

CoTryTask<Inode> MetaClientImpl::setIFlags(const UserInfo &userInfo, InodeId inode, IFlags iflags) {
  CHECK_READONLY();
  auto req = SetAttrReq::setIFlags(userInfo, inode, iflags);
  co_return (co_await retry(&IMetaServiceStub::setAttr, req)).then(EXTRACT(stat));
}

CoTryTask<Inode> MetaClientImpl::utimes(const UserInfo &userInfo,
                                        InodeId inodeId,
                                        const std::optional<Path> &path,
                                        bool followLastSymlink,
                                        std::optional<UtcTime> atime,
                                        std::optional<UtcTime> mtime,
                                        std::optional<UtcTime> clientTime) {
  CHECK_READONLY();
  auto req = SetAttrReq::utimes(userInfo,
                                PathAt(inodeId, path),
                                followLastSymlink ? AtFlags(AT_SYMLINK_FOLLOW) : AtFlags(AT_SYMLINK_NOFOLLOW),
                                atime,
                                mtime,
                                clientTime);
  auto inode = (co_await retry(&IMetaServiceStub::setAttr, req)).then(EXTRACT(stat));
  if (inode && lazyEofPending(*inode)) CO_RETURN_ON_ERROR(co_await resolveLazyEof(userInfo, *inode));
  co_return inode;
}

CoTryTask<Inode> MetaClientImpl::mkdirs(const UserInfo &userInfo,
                                        InodeId parent,
                                        const Path &path,
                                        Permission perm,
                                        bool recursive,
                                        std::optional<Layout> layout,
                                        bool blobDir) {
  CHECK_READONLY();
  if (layout.has_value()) {
    CO_RETURN_ON_ERROR(co_await updateLayout(*layout));
  }
  auto req = MkdirsReq(userInfo, PathAt(parent, path), meta::Permission(perm & ALLPERMS), recursive, layout, blobDir);
  co_return (co_await retry(&IMetaServiceStub::mkdirs, req)).then(EXTRACT(stat));
}

CoTryTask<Inode> MetaClientImpl::symlink(const UserInfo &userInfo,
                                         InodeId parent,
                                         const Path &path,
                                         const Path &target) {
  CHECK_READONLY();
  auto req = SymlinkReq(userInfo, PathAt(parent, path), target);
  co_return (co_await retry(&IMetaServiceStub::symlink, req)).then(EXTRACT(stat));
}

CoTryTask<Inode> MetaClientImpl::mknod(const UserInfo &userInfo,
                                       InodeId parent,
                                       const Path &path,
                                       Permission perm,
                                       Special::Kind kind) {
  CHECK_READONLY();
  auto req = MknodReq(userInfo, PathAt(parent, path), Permission(perm & ALLPERMS), kind);
  co_return (co_await retry(&IMetaServiceStub::mknod, req)).then(EXTRACT(stat));
}

CoTryTask<void> MetaClientImpl::removeImpl(RemoveReq &req) {
  if (req.recursive) {
    auto res = co_await stat(req.user, req.path.parent, req.path.path, false);
    CO_RETURN_ON_ERROR(res);
    req.inodeId = res->id;
  }
  co_return (co_await retry(&IMetaServiceStub::remove, req)).then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::remove(const UserInfo &userInfo,
                                       InodeId parent,
                                       const std::optional<Path> &path,
                                       bool recursive) {
  CHECK_READONLY();
  auto req = RemoveReq(userInfo, PathAt(parent, path), AtFlags(0), recursive, false);
  co_return co_await removeImpl(req);
}

CoTryTask<void> MetaClientImpl::unlink(const UserInfo &userInfo, InodeId parent, const Path &path) {
  CHECK_READONLY();
  auto req = RemoveReq(userInfo, PathAt(parent, path), AtFlags(0), false, true);
  co_return co_await removeImpl(req);
}

CoTryTask<void> MetaClientImpl::rmdir(const UserInfo &userInfo,
                                      InodeId parent,
                                      const std::optional<Path> &path,
                                      bool recursive) {
  CHECK_READONLY();
  auto req = RemoveReq(userInfo, PathAt(parent, path), AtFlags(AT_REMOVEDIR), recursive, true);
  co_return co_await removeImpl(req);
}

CoTryTask<Inode> MetaClientImpl::rename(const UserInfo &userInfo,
                                        InodeId srcParent,
                                        const Path &src,
                                        InodeId dstParent,
                                        const Path &dst,
                                        bool moveToTrash,
                                        uint8_t flags) {
  CHECK_READONLY();
  auto req = RenameReq(userInfo, PathAt(srcParent, src), PathAt(dstParent, dst), moveToTrash);
  if (flags) {
    req.flags = flags;
  }
  if (moveToTrash) {
    auto res = co_await stat(req.user, srcParent, src, false);
    CO_RETURN_ON_ERROR(res);
    req.inodeId = res->id;
  }
  auto result = co_await retry(&IMetaServiceStub::rename, req);
  CO_RETURN_ON_ERROR(result);
  if (result->stat.has_value()) {
    co_return std::move(*result->stat);
  }
  // NOTE: for compatibility, this maybe not atomic
  XLOGF(WARN, "rename doesn't return inode, server maybe not updated, stat dst after rename!");
  co_return co_await stat(userInfo, dstParent, dst, false /* don't follow symlink */);
}

CoTryTask<ListRsp> MetaClientImpl::list(const UserInfo &userInfo,
                                        InodeId inodeId,
                                        const std::optional<Path> &path,
                                        std::string_view prev,
                                        int32_t limit,
                                        bool needStatus) {
  auto req = ListReq(userInfo, PathAt(inodeId, path), std::string(prev), limit, needStatus);
  auto rsp = co_await retry(&IMetaServiceStub::list, req);
  CO_RETURN_ON_ERROR(rsp);
  std::vector<Inode *> lazy;
  for (auto &inode : rsp->inodes) {
    if (lazyEofPending(inode)) lazy.push_back(&inode);
  }
  if (!lazy.empty()) {
    // No per-entry error channel: an unverified length must not be returned.
    for (auto &resolved : co_await resolveLazyEof(userInfo, lazy)) CO_RETURN_ON_ERROR(resolved);
  }
  co_return rsp;
}

CoTryTask<Inode> MetaClientImpl::setLayout(const UserInfo &userInfo,
                                           InodeId inodeId,
                                           const std::optional<Path> &path,
                                           Layout layout) {
  CHECK_READONLY();
  auto req = SetAttrReq::setLayout(userInfo, PathAt(inodeId, path), AtFlags(), layout);
  co_return (co_await retry(&IMetaServiceStub::setAttr, req)).then(EXTRACT(stat));
}

#define CHECK_FILE(inode)                                                                                            \
  do {                                                                                                               \
    if (!inode.isFile()) {                                                                                           \
      co_return makeError(MetaCode::kNotFile, "Not file");                                                           \
    }                                                                                                                \
    if (auto valid = inode.asFile().layout.valid(false); valid.hasError()) {                                         \
      XLOGF(CRITICAL, "File {} has a invalid layout {}, error {}!", inode.id, inode.asFile().layout, valid.error()); \
      CO_RETURN_ERROR(valid);                                                                                        \
    }                                                                                                                \
  } while (0)

#define GET_RAW_ROUTING_INFO()                                  \
  auto routingInfo = mgmtd_->getRoutingInfo();                  \
  if (!routingInfo || !routingInfo->raw()) {                    \
    XLOGF(ERR, "RoutingInfo not ready");                        \
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady); \
  }                                                             \
  auto rawRoutingInfo = routingInfo->raw()

CoTryTask<uint64_t> MetaClientImpl::queryLength(const UserInfo &userInfo, const Inode &inode) {
  if (!storage_) {
    co_return makeError(StatusCode::kNotSupported, "storage client is not set");
  }
  CHECK_FILE(inode);
  GET_RAW_ROUTING_INFO();
  FileOperation fop(*storage_, *rawRoutingInfo, userInfo, inode, recorder);
  // As truncate: query past dynStripe unless this client honors it.
  auto result = co_await fop.queryChunks(false, dynStripe_ && config_.dynamic_stripe());
  CO_RETURN_ON_ERROR(result);
  co_return result->length;
}

CoTryTask<Inode> MetaClientImpl::truncateImpl(const UserInfo &userInfo,
                                              const Inode &inode,
                                              const size_t targetLength,
                                              bool *dataMayHaveChanged,
                                              std::optional<Uuid> exclusiveWriteToken,
                                              std::optional<UtcTime> mtime) {
  CHECK_READONLY();
  if (dataMayHaveChanged) *dataMayHaveChanged = false;
  auto reqInfo = RequestInfo::get();
  if (!storage_) {
    XLOGF(DFATAL, "Storage client is not set!!!");
    co_return makeError(MetaCode::kFoundBug, "Storage client is not set");
  }

  CHECK_FILE(inode);
  // Meta only learns of a truncate from the sync below, after the chunks are gone.
  if (inode.acl.iflags & FS_IMMUTABLE_FL) {
    co_return makeError(MetaCode::kNoPermission, fmt::format("FS_IMMUTABLE_FL set on inode {}", inode.id));
  }
  GET_RAW_ROUTING_INFO();
  FileOperation fop(*storage_, *rawRoutingInfo, userInfo, inode, recorder);

  // remove chunks
  size_t iter = 0;
  SCOPE_EXIT { truncateIters.addSample(iter); };
  bool more = true;
  uint64_t removed = 0;
  while (more) {
    if (reqInfo && reqInfo->canceled()) {
      XLOGF(WARN, "Request canceled by {}, stop truncate", reqInfo->describe());
      co_return makeError(MetaCode::kRequestCanceled, "request canceled, stop truncate");
    }

    iter++;
    // todo: it's better to set limit based on chunk cnt
    // if (config_.remove_chunks_max_iters() != 0 && iter > config_.remove_chunks_max_iters()) {
    //   auto msg = fmt::format("truncate {} to {}, current iter {} > max {}, removed {}",
    //                          inode.id,
    //                          targetLength,
    //                          iter,
    //                          config_.remove_chunks_max_iters(),
    //                          more);
    //   XLOG(ERR, msg);
    //   co_return makeError(MetaCode::kMoreChunksToRemove, msg);
    // }

    // A batch can partly succeed before returning even a deterministic error.
    // Keep this flag set through all later iterations and metadata operations.
    if (dataMayHaveChanged) *dataMayHaveChanged = true;
    auto remove = co_await fop.removeChunks(targetLength,
                                            config_.remove_chunks_batch_size(),
                                            dynStripe_ && config_.dynamic_stripe(),
                                            {});
    CO_RETURN_ON_ERROR(remove);
    removed += remove->first;
    more = remove->second;
    XLOGF(INFO, "truncate {} to {}, removed {}, more {}", inode.id, targetLength, removed, more);
    if (remove->first == 0 && more) {
      auto msg =
          fmt::format("truncate {} to {}, removed 0 chunk in this iter, but has more to remove, total removed {}",
                      inode.id,
                      targetLength,
                      removed);
      XLOG(CRITICAL, msg);
      co_return makeError(MetaCode::kFoundBug, msg);
    }
  }

  auto stripe = inode.asFile().layout.stripeForEndOffset(targetLength);
  if (inode.asFile().dynStripe && inode.asFile().dynStripe < stripe) {
    CO_RETURN_ON_ERROR(co_await extendStripe(userInfo, inode.id, stripe));
  }

  // truncate last chunk
  CO_RETURN_ON_ERROR(co_await fop.truncateChunk(targetLength));

  // issue a sync request
  auto req = SyncReq(userInfo, inode.id, true, std::nullopt, mtime, true /* truncated */);
  req.truncateHint = VersionedLength{targetLength, inode.asFile().truncateVer};
  req.exclusiveWriteToken = exclusiveWriteToken;
  // Holding the open's credential, the caller has no write in flight on this inode
  // and no other writer opened since, so Meta trusts the target without a query.
  attachExclusiveWrite(req.inode, req.exclusiveWriteToken);
  co_return (co_await retry(&IMetaServiceStub::sync, req, config_.retry_sync().resolve(config_.retry_default())))
      .then(EXTRACT(stat));
}

CoTryTask<Inode> MetaClientImpl::truncate(const UserInfo &userInfo,
                                          InodeId inodeId,
                                          uint64_t length,
                                          bool *dataMayHaveChanged,
                                          std::optional<UtcTime> mtime,
                                          std::optional<Uuid> exclusiveWriteToken) {
  CHECK_READONLY();
  if (dataMayHaveChanged) *dataMayHaveChanged = false;
  CO_RETURN_ON_ERROR(checkExplicitToken(exclusiveWriteToken, length));
  auto inode = co_await stat(userInfo, inodeId, std::nullopt, true);
  CO_RETURN_ON_ERROR(inode);
  co_return co_await truncateImpl(userInfo, *inode, length, dataMayHaveChanged, exclusiveWriteToken, mtime);
}

CoTryTask<Inode> MetaClientImpl::sync(const UserInfo &userInfo,
                                      InodeId inode,
                                      bool readded,
                                      bool written,
                                      std::optional<VersionedLength> hint) {
  co_return co_await sync(userInfo, inode, written, OPTIONAL_TIME(readded), OPTIONAL_TIME(written), hint);
}

CoTryTask<Inode> MetaClientImpl::sync(const UserInfo &userInfo,
                                      InodeId inode,
                                      bool updateLength,
                                      const std::optional<UtcTime> atime,
                                      const std::optional<UtcTime> mtime,
                                      std::optional<VersionedLength> hint,
                                      bool timeNeutral) {
  auto flags = updateLength ? SyncFlags::kUpdateLength : SyncFlags::kNone;
  if (timeNeutral) flags |= SyncFlags::kTimeNeutral;
  co_return (co_await sync(userInfo, inode, flags, atime, mtime, hint)).then(EXTRACT(stat));
}

CoTryTask<SyncRsp> MetaClientImpl::sync(const UserInfo &userInfo,
                                        InodeId inode,
                                        SyncFlags flags,
                                        std::optional<UtcTime> atime,
                                        std::optional<UtcTime> mtime,
                                        std::optional<VersionedLength> hint) {
  if (!!(flags & ~SyncFlags::kAll)) co_return makeError(StatusCode::kInvalidArg, "unknown sync flag");
  if (!!(flags & SyncFlags::kUpdateLength) || mtime) {
    CHECK_READONLY();
  }
  auto req = SyncReq(userInfo, inode, !!(flags & SyncFlags::kUpdateLength), atime, mtime, false, hint);
  req.timeNeutral = !!(flags & SyncFlags::kTimeNeutral);
  req.dataSync = !!(flags & SyncFlags::kDataOnly);
  req.allowLazyEof = !!(flags & SyncFlags::kAllowLazyEof);
  // Meta uses the credential only for truncates so far, and ignores it here at no
  // cost. Echoing it on every sync lets a later use be a server-only change.
  attachExclusiveWrite(req.inode, req.exclusiveWriteToken);
  auto result = co_await retry(&IMetaServiceStub::sync, req, config_.retry_sync().resolve(config_.retry_default()));
  // DataOnly returns a write acknowledgement. Ordinary sync exposes precise
  // attributes; any remaining lazy result has no write-time/session side effects.
  if (result && !req.dataSync && lazyEofPending(result->stat)) {
    CO_RETURN_ON_ERROR(co_await resolveLazyEof(userInfo, result->stat));
  }
  co_return result;
}

CoTryTask<Inode> MetaClientImpl::hardLink(const UserInfo &userInfo,
                                          InodeId oldParent,
                                          const std::optional<Path> &oldPath,
                                          InodeId newParent,
                                          const Path &newPath,
                                          bool followLastSymlink) {
  CHECK_READONLY();
  auto req = HardLinkReq(userInfo,
                         PathAt(oldParent, oldPath),
                         PathAt(newParent, newPath),
                         followLastSymlink ? AtFlags(AT_SYMLINK_FOLLOW) : AtFlags(AT_SYMLINK_NOFOLLOW));
  auto inode = (co_await retry(&IMetaServiceStub::hardLink, req)).then(EXTRACT(stat));
  if (inode && lazyEofPending(*inode)) CO_RETURN_ON_ERROR(co_await resolveLazyEof(userInfo, *inode));
  co_return inode;
}

CoTryTask<Inode> MetaClientImpl::extendStripe(const UserInfo &userInfo, InodeId inodeId, uint32_t stripe) {
  CHECK_READONLY();
  auto req = SetAttrReq::extendStripe(userInfo, inodeId, stripe);
  co_return (co_await retry(&IMetaServiceStub::setAttr, req)).then(EXTRACT(stat));
}

CoTryTask<Void> MetaClientImpl::testRpc() {
  co_return (co_await retry(&IMetaServiceStub::testRpc, TestRpcReq{{}, PathAt("/test-rpc/path/dir1/dir2/file/file3")}))
      .then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::lockDirectory(const UserInfo &userInfo,
                                              InodeId inode,
                                              LockDirectoryReq::LockAction action) {
  CHECK_READONLY();
  co_return (co_await retry(&IMetaServiceStub::lockDirectory, LockDirectoryReq{userInfo, inode, action}))
      .then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::startMigration(const UserInfo &userInfo, InodeId inode, Layout layout) {
  CHECK_READONLY();
  co_return (co_await retry(&IMetaServiceStub::startMigration, StartMigrationReq{userInfo, inode, layout}))
      .then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::completeMigration(const UserInfo &userInfo, InodeId inode) {
  CHECK_READONLY();
  co_return (co_await retry(&IMetaServiceStub::completeMigration, CompleteMigrationReq{userInfo, inode}))
      .then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::removeSecondLayout(const UserInfo &userInfo, InodeId inode) {
  CHECK_READONLY();
  co_return (co_await retry(&IMetaServiceStub::removeSecondLayout, RemoveSecondLayoutReq{userInfo, inode}))
      .then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::setPhysicalSize(const UserInfo &userInfo,
                                                InodeId inode,
                                                std::optional<uint64_t> physicalSize) {
  CHECK_READONLY();
  co_return (co_await retry(&IMetaServiceStub::setAttr, SetAttrReq::setPhysicalSize(userInfo, inode, physicalSize)))
      .then(RETURN_VOID);
}

CoTryTask<void> MetaClientImpl::reportReadSessions(std::vector<InodeId> inodes, UtcTime observedAt) {
  co_return co_await reportReadSessions(std::move(inodes), [observedAt](auto &) { return observedAt; });
}

CoTryTask<void> MetaClientImpl::reportReadSessions(std::vector<InodeId> inodes, ReadSessionSampler sampler) {
  CO_RETURN_ON_ERROR(ReportReadSessionsReq::validInodes(inodes));
  if (!sampler) co_return makeError(StatusCode::kInvalidArg, "missing read-session sampler");
  const auto cancellation = co_await folly::coro::co_current_cancellation_token;
  std::optional<Status> firstError;
  for (size_t offset = 0; offset < inodes.size();) {
    if (cancellation.isCancellationRequested()) co_return makeError(MetaCode::kRequestCanceled);
    const auto count = std::min<size_t>(config_.read_session_report_batch_size(), inodes.size() - offset);
    ReportReadSessionsReq req;
    req.inodes.assign(inodes.begin() + offset, inodes.begin() + offset + count);
    offset += count;
    req.observedAt = sampler(req.inodes);
    if (req.inodes.empty()) continue;
    CO_RETURN_ON_ERROR(req.valid());
    // Drain the bounded retry before releasing ClientContext's referenced waiter.
    // Keep the original sample time: these files may have closed since collection.
    auto result = co_await co_withCancellation(CancellationToken{},
                                               retry(&IMetaServiceStub::reportReadSessions,
                                                     req,
                                                     config_.retry_read_sessions().resolve(config_.retry_default())));
    if (!result && !firstError) firstError = std::move(result.error());
  }
  if (firstError) co_return makeError(std::move(*firstError));
  co_return Void{};
}

CoTryTask<Void> MetaClientImpl::batchUpdateAtime(const UserInfo &userInfo, std::vector<InodeId> inodes) {
  auto maxBatchSize = config_.max_atime_batch_size();

  // Any server can accept a batch. It groups inodes by owner, handles local
  // updates and forwards the rest to the corresponding servers.
  for (size_t i = 0; i < inodes.size(); i += maxBatchSize) {
    auto end = std::min(i + maxBatchSize, inodes.size());
    std::vector<InodeId> batch(inodes.begin() + i, inodes.begin() + end);
    auto req = BatchUpdateAtimeReq(userInfo, std::move(batch));
    auto rsp = co_await retry(&IMetaServiceStub::batchUpdateAtime, req);
    if (!rsp) {
      XLOGF(WARN, "batchUpdateAtime failed: {}", rsp.error());
    }
  }

  co_return Void{};
}

int64_t MetaClientImpl::atimeGetBucketId() const {
  auto now = UtcClock::now();
  auto secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
  auto interval = std::chrono::duration_cast<std::chrono::seconds>(config_.atime_collector().dedup_interval()).count();
  return interval > 0 ? secs / interval : 0;
}

MetaClientImpl::AtimeDedupBucket &MetaClientImpl::atimeGetCurrentBucket(int64_t curBucketId) {
  for (auto &b : atimeDedupBuckets_) {
    if (b.bucketId.load(std::memory_order_acquire) == curBucketId) return b;
  }
  std::lock_guard lock(atimeDedupRotateMtx_);
  for (auto &b : atimeDedupBuckets_) {
    if (b.bucketId.load(std::memory_order_acquire) == curBucketId) return b;
  }
  auto prevId = curBucketId - 1;
  auto &victim = (atimeDedupBuckets_[0].bucketId.load(std::memory_order_relaxed) != prevId) ? atimeDedupBuckets_[0]
                                                                                            : atimeDedupBuckets_[1];
  victim.clear();
  victim.bucketId.store(curBucketId, std::memory_order_release);
  return victim;
}

bool MetaClientImpl::atimeIsDedupRecent(InodeId id) {
  auto minBucketId = atimeGetBucketId() - 1;
  for (auto &b : atimeDedupBuckets_) {
    if (b.bucketId.load(std::memory_order_acquire) >= minBucketId && b.contains(id)) return true;
  }
  return false;
}

void MetaClientImpl::atimeMarkDeduped(const std::vector<InodeId> &ids) {
  auto curBucketId = atimeGetBucketId();
  auto &bucket = atimeGetCurrentBucket(curBucketId);
  auto maxEntries = config_.atime_collector().max_dedup_entries();
  for (auto id : ids) {
    bucket.insert(id, maxEntries);
  }
}

bool MetaClientImpl::reportAtime(InodeId id) {
  if (!config_.atime_collector().enable()) return false;
  atimeReceived.addSample(1);
  if (atimeIsDedupRecent(id)) {
    atimeDedupFiltered.addSample(1);
    return true;
  }
  auto maxPerShard = config_.atime_collector().max_buffer_entries() / kAtimeShards;
  return atimeBuffer_.withLock(
      [&](folly::F14FastSet<InodeId> &set) {
        // Already queued is accepted even if this shard has reached its limit.
        if (set.contains(id)) return true;
        if (set.size() >= maxPerShard) {
          atimeBufferDropped.addSample(1);
          return false;
        }
        set.insert(id);
        return true;
      },
      id);
}

CoTask<void> MetaClientImpl::flushAtime() {
  if (!config_.atime_collector().enable()) co_return;

  size_t count = 0;
  atimeBuffer_.iterate([&](folly::F14FastSet<InodeId> &set) { count += set.size(); });

  auto now = UtcClock::now();
  auto lastFlush = UtcTime::fromMicroseconds(atimeLastFlushTimeUs_.load(std::memory_order_relaxed));
  bool shouldFlush = (count >= config_.atime_collector().flush_min_count()) ||
                     (count > 0 && (now - lastFlush) >= config_.atime_collector().flush_max_delay());

  atimeBufferSize.set(count);
  size_t dedupSize = 0;
  auto minBucketId = atimeGetBucketId() - 1;
  for (auto &b : atimeDedupBuckets_) {
    if (b.bucketId.load(std::memory_order_relaxed) >= minBucketId) dedupSize += b.count.load(std::memory_order_relaxed);
  }
  atimeDedupSize.set(dedupSize);

  if (!shouldFlush) co_return;

  std::vector<InodeId> inodes;
  atimeBuffer_.iterate([&](folly::F14FastSet<InodeId> &set) {
    inodes.insert(inodes.end(), set.begin(), set.end());
    set.clear();
  });
  if (inodes.empty()) co_return;

  atimeFlushTotal.addSample(1);
  atimeFlushedInodes.addSample(inodes.size());
  XLOGF(INFO, "MetaClient flushing {} atime inodes", inodes.size());
  atimeMarkDeduped(inodes);
  auto begin = SteadyClock::now();
  auto res = co_await batchUpdateAtime(flat::UserInfo{}, std::move(inodes));
  atimeFlushLatency.addSample(SteadyClock::now() - begin);
  if (!res) {
    atimeFlushFailed.addSample(1);
    XLOGF(WARN, "MetaClient flushAtime failed: {}", res.error());
  }
  atimeLastFlushTimeUs_.store(UtcClock::now().toMicroseconds(), std::memory_order_relaxed);
}

CoTask<void> MetaClientImpl::finalFlushAtime() {
  if (!config_.atime_collector().enable()) {
    atimeBuffer_.iterate([](folly::F14FastSet<InodeId> &set) { set.clear(); });
    co_return;
  }
  std::vector<InodeId> inodes;
  atimeBuffer_.iterate([&](folly::F14FastSet<InodeId> &set) {
    inodes.insert(inodes.end(), set.begin(), set.end());
    set.clear();
  });
  if (inodes.empty()) co_return;
  XLOGF(INFO, "MetaClient final flushing {} atime inodes", inodes.size());

  // Send a single best-effort RPC without retries.
  auto serverResult = co_await getServerNode();
  if (!serverResult) {
    XLOGF(WARN, "MetaClient final atime flush: no server available");
    co_return;
  }

  net::UserRequestOptions options;
  options.timeout = config_.retry_default().rpc_timeout();

  auto maxBatchSize = config_.max_atime_batch_size();
  for (size_t i = 0; i < inodes.size(); i += maxBatchSize) {
    auto end = std::min(i + maxBatchSize, inodes.size());
    std::vector<InodeId> batch(inodes.begin() + i, inodes.begin() + end);
    auto req = BatchUpdateAtimeReq(flat::UserInfo{}, std::move(batch));
    req.client = clientId_;
    req.clientFeatures = kSupportedClientFeatures;
    auto rsp = co_await serverResult->stub->batchUpdateAtime(req, options);
    if (!rsp) {
      XLOGF(WARN, "MetaClient final atime flush batch failed: {}", rsp.error());
    }
  }
}

}  // namespace hf3fs::meta::client
