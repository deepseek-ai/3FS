#pragma once

#include <algorithm>
#include <atomic>
#include <fmt/format.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/ViaIfAsync.h>
#include <folly/lang/Align.h>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "common/net/AccessControlList.h"
#include "common/net/MessageHeader.h"
#include "common/net/Network.h"
#include "common/net/Transport.h"
#include "common/net/Waiter.h"
#include "common/net/http/HttpParser.h"
#include "common/serde/CallContext.h"
#include "common/serde/MessagePacket.h"
#include "common/serde/Serde.h"
#include "common/serde/Services.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "common/utils/ZSTD.h"

namespace hf3fs::net {

class IOWorker;

class Processor {
 public:
  struct Config : public ConfigBase<Config> {
    // TODO: directly use CoroutinesPool::Config
    // Admission limit for requests without a dedicated pool, compared against
    // all in-flight requests (pooled ones bypass the check but still count).
    // Must exceed the total capacity (coroutines + queue) of all dedicated
    // pools, or saturated pools alone can starve non-pooled admission.
    CONFIG_HOT_UPDATED_ITEM(max_processing_requests_num, 4096ul);
    CONFIG_ITEM(max_coroutines_num, 256ul);
    CONFIG_HOT_UPDATED_ITEM(enable_coroutines_pool, true);
    CONFIG_HOT_UPDATED_ITEM(response_compression_level, 1u);
    CONFIG_HOT_UPDATED_ITEM(response_compression_threshold, 128_KB);
    // HTTP authentication token.  Every HTTP request must carry an
    // "Authorization: Bearer <token>" header that matches this value.
    // A non-empty default is provided so that HTTP API is never exposed
    // without authentication, even if the deployer forgets to configure it.
    CONFIG_HOT_UPDATED_ITEM(http_auth_token, std::string{"hf3fs-default-http-token"});
    // HTTP permission ceiling, intersected with the peer-IP ACL: ro / rw / admin.
    CONFIG_HOT_UPDATED_ITEM(http_access_level, std::string{"ro"}, [](const std::string &level) {
      return level == "ro" || level == "rw" || level == "admin";
    });
    // Refuse requests whose client-side timeout budget already elapsed on the server (e.g.
    // after a long queue wait): the client has given up on them, so processing them would be
    // wasted work.  The check runs as late as possible — right before the service method is
    // invoked (see serde::CallContext::call) — using a steady-clock receive time, and replies
    // with RPCCode::kRequestExpired (never kTimeout, so that it is distinguishable from a
    // client-generated timeout).
    CONFIG_HOT_UPDATED_ITEM(reject_expired_requests, true);
    // Whether to unpack the message synchronously in the current thread instead
    // of dispatching unpackMsg to a thread pool via executor_.pickNext().add.
    // Defaults to false; setting it to true trades throughput for lower latency
    // and avoids queueing on the IO thread.  When false, the processor thread that
    // unpacks a batch also runs its last request instead of dispatching it again.
    CONFIG_HOT_UPDATED_ITEM(unpack_msg_in_current_thread, false);
    // Per-peer-IP whitelist access control (admin / ro / rw). Off by default, so
    // existing deployments are unaffected.
    CONFIG_OBJ(access_control, AccessControlList::Config);
  };

  struct Job {
    IOBufPtr buf;
    serde::MessagePacket<> packet;
    TransportPtr tr;
  };

  explicit Processor(serde::Services &serdeServices, CPUExecutorGroup &executor, const Config &config)
      : serdeServices_(serdeServices),
        executor_(executor),
        config_(config),
        accessControl_(config.access_control()) {}

  void processMsg(MessageWrapper wrapper, TransportPtr tr) {
    // The processing count is not read here: it is written by every request on the processor threads, and reading
    // it on the IO thread for each message is costly.  Over-limit requests are refused (and logged) in
    // tryToProcessSerdeRequest.
    if (config_.unpack_msg_in_current_thread()) {
      unpackMsg(wrapper, tr, nullptr);
    } else {
      // The processor thread that unpacks the batch also runs its last request, saving a second handoff.
      auto &executor = executor_.pickNext();
      executor.add([this, &executor, wrapper = std::move(wrapper), tr = std::move(tr)]() mutable {
        unpackMsg(wrapper, tr, &executor);
      });
    }
  }

  // Dispatch an HTTP request to a thread pool for processing.
  void processHttpMsg(http::HttpRequest request, TransportPtr tr) {
    auto flags = flags_.load(std::memory_order_acquire);
    while (!needRefuse(flags)) {
      if (flags_.compare_exchange_weak(flags, flags + kCountInc)) {
        addProcessingSample(1);
        processHttpRequest(std::move(request), std::move(tr)).scheduleOn(&executor_.pickNext()).start();
        return;
      }
    }
    auto reason = isStopped(flags) ? "server stopped" : "server overloaded";
    XLOGF_EVERY_MS(WARN,
                   1000,
                   "HTTP request rejected: peer {}, path {}, status 503, reason {}, processing {}",
                   tr->describe(),
                   httpLogPath(request.path),
                   reason,
                   processingRequestsNum(flags));
    sendHttpError(tr, 503, "Service Unavailable", serde::toJsonString(http::HttpErrorBody{std::string(reason)}));
  }

  // Route requests to dedicated coroutine pools. Pooled requests bypass the
  // max_processing_requests_num check and use the pool's own admission limits.
  void setCoroutinesPoolGetter(auto &&g) { coroutinesPoolGetter_ = std::forward<decltype(g)>(g); }

  // Why a request was refused; reported in the refusal log/metrics.
  enum class RefuseReason { Stopped, Limit, PoolFull };

  Result<Void> start(std::string_view = {}) {
    // Load the whitelist eagerly: without this, the first requests after startup would
    // race with the first load and be rejected by the fail-closed null snapshot. A
    // failed load is not fatal (allowed() keeps failing closed until a later reload
    // succeeds); periodic reloads are driven by a ServiceGroup background coroutine.
    if (accessControl_.enabled()) {
      auto result = accessControl_.reload();
      XLOGF_IF(ERR, result.hasError(), "AccessControlList initial load failed: {}", result.error());
    }
    return Void{};
  }

  const AccessControlList &accessControl() const { return accessControl_; }

  void stopAndJoin();

  void setFrozen(bool frozen, bool isRDMA) {
    auto flags = (isRDMA ? kFrozenRDMA : kFrozenTCP);
    if (frozen) {
      flags_ |= flags;
    } else {
      flags_ &= ~flags;
    }
  }

 protected:
  // `currentExecutor` is the processor executor running this call, or nullptr when called from an IO/event
  // thread; when set, the last request of the batch runs on it inline.
  void unpackMsg(MessageWrapper &wrapper, TransportPtr &tr, folly::Executor *currentExecutor) {
    while (wrapper.length()) {
      // 1. check the message is complete.
      if (UNLIKELY(!wrapper.headerComplete() || !wrapper.messageComplete())) {
        XLOGF(ERR,
              "Message is not complete! {} < {}, peer: {}",
              wrapper.length(),
              wrapper.headerComplete() ? wrapper.header().size : 0,
              tr->describe());
        tr->invalidate();
        return;
      }

      if (LIKELY(wrapper.isSerdeMessage())) {
        bool last = wrapper.messageLength() == wrapper.length();
        unpackSerdeMsg(wrapper.cloneMessage(), wrapper.header().checksum, tr, currentExecutor, last);
        wrapper.next();
        continue;
      }

      XLOGF(ERR, "Message is invalid", tr->describe());
      tr->invalidate();
      return;
    }
  }

  Result<Void> decompressSerdeMsg(IOBufPtr &buf, TransportPtr &tr);

  void unpackSerdeMsg(IOBufPtr buf, uint32_t checksumIn, TransportPtr tr, folly::Executor *currentExecutor, bool last) {
    // 1. check checksum. (without timestamp part)
    bool isCompressed = MessageHeader::isCompressed(checksumIn);
    auto checksum = Checksum::calcSerde(buf->data(), buf->length(), isCompressed);
    if (UNLIKELY(checksumIn != checksum)) {
      XLOGF(ERR, "checksum is not matched! {:X} != {:X}, peer: {}", checksumIn, checksum, tr->describe());
      tr->invalidate();
      return;
    }
    // message is verified by checksum and serde deserialize.

    if (isCompressed) {
      auto result = decompressSerdeMsg(buf, tr);
      if (UNLIKELY(!result)) {
        return;
      }
    }

    auto view = std::string_view{reinterpret_cast<const char *>(buf->data()), buf->length()};
    serde::MessagePacket<> packet;
    auto deserializeResult = serde::deserialize(packet, view);
    if (UNLIKELY(!deserializeResult)) {
      XLOGF(ERR, "Message buffer deserialize failed {}!, peer: {}", deserializeResult.error(), tr->describe());
      tr->invalidate();
      return;
    }

    // 2. check this message is request or response.
    // The steady-clock receive time backs expiry decisions (CallContext::isExpired): unlike the
    // UtcClock timestamps below (kept for metrics), it never jumps with realtime clock adjustments.
    auto receivedAt = RelativeTime::now();
    if (packet.timestamp) {
      if (packet.isRequest()) {
        packet.timestamp->serverReceived = UtcClock::now().time_since_epoch().count();
      } else {
        packet.timestamp->clientReceived = UtcClock::now().time_since_epoch().count();
      }
    }
    if (packet.flags & serde::EssentialFlags::IsReq) {
      // is request.
      XLOGF(DBG, "receive request {}:{}", packet.serviceId, packet.methodId);
      tryToProcessSerdeRequest(std::move(buf), packet, std::move(tr), receivedAt, currentExecutor, last);
    } else {
      // is response.
      XLOGF(DBG, "receive response {}:{}", packet.serviceId, packet.methodId);
      Waiter::instance().post(packet, std::move(buf));
    }
  }

  // Access level of the transport's peer, cached per connection: the peer IPs are
  // fixed for a transport's lifetime, so the whitelist decision is computed once and
  // stored in the transport's cache slot packed with AccessControlList::cacheKey().
  // A whitelist reload or an ip_mode change alters the key, so the entry misses and
  // the level is recomputed; the steady-state cost is one relaxed atomic load.
  net::AccessLevel peerAccessLevel(net::Transport &tr) {
    if (!accessControl_.enabled()) {
      return net::AccessLevel::kAdmin;
    }
    constexpr uint64_t kKeyMask = ~uint64_t{0xff};
    auto key = accessControl_.cacheKey();
    auto &slot = tr.aclCacheSlot();
    auto cached = slot.load(std::memory_order_relaxed);
    if (LIKELY((cached & kKeyMask) == key)) {
      return net::AccessLevel(cached & 0xff);
    }
    auto level = accessControl_.allowed(tr.peerIP(), tr.peerIPFromGID());
    slot.store(key | uint64_t(level), std::memory_order_relaxed);
    return level;
  }

  CoTask<void> processSerdeRequest(IOBufPtr buf,
                                   serde::MessagePacket<> packet,
                                   TransportPtr tr,
                                   RelativeTime receivedAt);

  void tryToProcessSerdeRequest(IOBufPtr buf,
                                serde::MessagePacket<> &packet,
                                TransportPtr tr,
                                RelativeTime receivedAt,
                                folly::Executor *currentExecutor,
                                bool last);

  // Nothing waits for the result of a request: start it with this callback rather than with start(), which
  // allocates a folly::Promise/SemiFuture pair only to discard the result.
  static constexpr auto kIgnoreResult = [](auto &&) {};

  void refuseSerdeRequest(serde::MessagePacket<> &packet, TransportPtr tr, size_t flags, RefuseReason reason);

  size_t addProcessing() {
    auto flags = flags_.fetch_add(kCountInc);
    addProcessingSample(1);
    return flags;
  }

  void subProcessing() {
    flags_ -= kCountInc;
    addProcessingSample(-1);
  }

  static void addProcessingSample(int64_t delta);  // defined in Processor.cc

  // Process a single HTTP request: route lookup, JSON deserialization, method call, JSON response.
  CoTask<void> processHttpRequest(http::HttpRequest request, TransportPtr tr) {
    std::string response;
    bool keepAlive = false;
    auto guard = folly::makeGuard([&] {
      // Release admission before sending: an inline write can drain the response
      // and admit the next pipelined request before this coroutine returns.
      subProcessing();
      if (!response.empty()) {
        tr->sendHttpResponse(std::move(response), keepAlive);
      }
    });
    auto respond = [&](int code, std::string_view status, std::string_view body, bool reuse = false) {
      response = http::HttpResponse::make(code, status, body, reuse);
      keepAlive = reuse;
    };

    auto flags = flags_.load(std::memory_order_acquire);
    if (UNLIKELY(isStopped(flags))) {
      XLOGF_EVERY_MS(WARN,
                     1000,
                     "HTTP request rejected: peer {}, path {}, status 503, reason server stopped",
                     tr->describe(),
                     httpLogPath(request.path));
      respond(503, "Service Unavailable", serde::toJsonString(http::HttpErrorBody{"server stopped"}));
      co_return;
    }

    // Validate HTTP auth token if configured.
    {
      auto expectedToken = config_.http_auth_token();
      if (!expectedToken.empty()) {
        // Expect "Authorization: Bearer <token>"
        std::string_view auth = request.authorization;
        constexpr std::string_view kBearerPrefix = "Bearer ";
        bool authorized = false;
        if (auth.size() > kBearerPrefix.size() && auth.substr(0, kBearerPrefix.size()) == kBearerPrefix) {
          auto providedToken = auth.substr(kBearerPrefix.size());
          authorized = (providedToken == expectedToken);
        }
        if (!authorized) {
          XLOGF_EVERY_MS(WARN,
                         1000,
                         "HTTP request rejected: peer {}, path {}, status 401, reason invalid or missing auth token",
                         tr->describe(),
                         httpLogPath(request.path));
          respond(401, "Unauthorized", serde::toJsonString(http::HttpErrorBody{"invalid or missing auth token"}));
          co_return;
        }
      }
    }

    // The parser preserves all methods; only POST is supported by HTTP RPC.
    if (request.method != "POST") {
      XLOGF_EVERY_MS(WARN,
                     1000,
                     "HTTP request rejected: peer {}, method {}, path {}, status 405, reason only POST is supported",
                     tr->describe(),
                     httpLogPath(request.method),
                     httpLogPath(request.path));
      respond(405, "Method Not Allowed", serde::toJsonString(http::HttpErrorBody{"only POST is supported"}));
      co_return;
    }

    // Look up route.
    auto *route = serdeServices_.findHttpRoute(request.path);
    if (!route) {
      XLOGF_EVERY_MS(WARN,
                     1000,
                     "HTTP request rejected: peer {}, path {}, status 404, reason unknown route",
                     tr->describe(),
                     httpLogPath(request.path));
      respond(404, "Not Found", serde::toJsonString(http::HttpErrorBody{"unknown route: " + request.path}));
      co_return;
    }

    // Construct a minimal CallContext for the service method.
    serde::MessagePacket<> packet;
    packet.serviceId = route->serviceId;
    packet.methodId = route->methodId;
    packet.flags = serde::EssentialFlags::IsReq;
    auto &service = serdeServices_.getServiceById(packet.serviceId, false);
    // Snapshot the hot-updated HTTP ceiling for this request. AccessLevel is ordered
    // from most to least privileged, so max intersects it with the peer-IP ACL.
    auto httpAccessLevel = config_.http_access_level();
    auto accessLevel = httpAccessLevel == "admin" ? net::AccessLevel::kAdmin
                       : httpAccessLevel == "rw"  ? net::AccessLevel::kRW
                                                  : net::AccessLevel::kRO;
    if (service.accessControl) {
      accessLevel = std::max(accessLevel, peerAccessLevel(*tr));
    }
    // Unclassified services require admin over HTTP, even if they bypass peer-IP
    // ACLs. Dynamic methods are checked after deserialization using the same ceiling.
    auto methodAccess = service.access != nullptr ? service.access(packet.methodId) : serde::MethodAccess::Admin;
    if (accessLevel == net::AccessLevel::kDenied ||
        (methodAccess == serde::MethodAccess::Admin && accessLevel != net::AccessLevel::kAdmin) ||
        (accessLevel == net::AccessLevel::kRO && methodAccess == serde::MethodAccess::Write)) {
      auto code = (accessLevel != net::AccessLevel::kDenied && methodAccess == serde::MethodAccess::Write)
                      ? StatusCode::kReadOnlyMode
                      : StatusCode::kAccessDenied;
      std::string_view reason = accessLevel == net::AccessLevel::kDenied ? "access denied by access control list"
                                : methodAccess == serde::MethodAccess::Admin
                                    ? "admin method denied for non-admin HTTP access"
                                    : "write method denied for read-only HTTP access";
      XLOGF_EVERY_MS(WARN,
                     1000,
                     "HTTP request rejected: peer {}, path {}, status 403, reason {}, error {}({})",
                     tr->describe(),
                     httpLogPath(request.path),
                     reason,
                     StatusCode::toString(code),
                     code);
      respond(403,
              "Forbidden",
              serde::toJsonString(http::HttpErrorBody{fmt::format("{}: {}", StatusCode::toString(code), reason)}));
      co_return;
    }
    serde::CallContext ctx(packet, tr, service);
    ctx.setHttp(true);
    ctx.setPeerAccessLevel(accessLevel);

    // Call the type-erased HTTP handler.
    // The handler returns the serialized Result<RspType> (either {"value":{...}} or
    // {"error":{...}}) plus a flag for dynamic-method access-control denials.
    auto result = co_await folly::coro::co_awaitTry(route->handler(route->serviceObj, ctx, request.body));

    if (result.hasException()) {
      // Unexpected exception — framework-level error, use HTTP 500.
      XLOGF_EVERY_MS(ERR,
                     1000,
                     "HTTP handler exception: peer {}, path {}, status 500, exception {}",
                     tr->describe(),
                     httpLogPath(request.path),
                     result.exception().class_name());
      respond(500,
              "Internal Server Error",
              serde::toJsonString(http::HttpErrorBody{std::string(result.exception().what())}));
    } else if (UNLIKELY(result->value().accessDenied)) {
      // Dynamic-method denial, decided inside the handler after deserialization: same
      // uniform HTTP 403 as the static checks above. The body stays the serialized
      // error Result carrying kAccessDenied / kReadOnlyMode.
      XLOGF_EVERY_MS(WARN,
                     1000,
                     "HTTP request rejected: peer {}, path {}, status 403, reason dynamic request access denied",
                     tr->describe(),
                     httpLogPath(request.path));
      respond(403, "Forbidden", result->value().body);
    } else {
      // The handler always succeeds with a JSON string (Result<T> is serialized inside the handler).
      respond(200, "OK", result->value().body, request.keepAlive);
    }
  }

  static std::string httpLogPath(std::string_view path) {
    // Bound and escape untrusted request fields so they cannot flood or forge log lines.
    return serde::toJsonString(path.substr(0, 256));
  }

  void sendHttpResponse(TransportPtr &tr, int code, std::string_view status, std::string_view body, bool keepAlive) {
    auto httpResp = http::HttpResponse::make(code, status, body, keepAlive);
    tr->sendHttpResponse(std::move(httpResp), keepAlive);
  }

  void sendHttpError(TransportPtr &tr, int code, std::string_view status, std::string_view body) {
    sendHttpResponse(tr, code, status, body, false);
  }

  inline bool needRefuse(size_t flags, bool bypassLimit = false) const {
    if (isStopped(flags)) return true;
    return !bypassLimit && processingRequestsNum(flags) >= config_.max_processing_requests_num();
  }
  inline RefuseReason refuseReason(size_t flags) const {
    return isStopped(flags) ? RefuseReason::Stopped : RefuseReason::Limit;
  }
  inline bool isStopped(size_t flags) const { return flags & kStopFlag; }
  inline bool isFrozen(size_t flags, bool isRDMA) const { return flags & (isRDMA ? kFrozenRDMA : kFrozenTCP); }
  inline size_t processingRequestsNum(size_t flags) const { return flags / kCountInc; }

 private:
  struct PreparedJob;
  struct KeyedPoolAdmission {
    size_t outstanding = 0;
    folly::Function<void()> stop;
  };
  enum class KeyedRefuseReason { kUidFull, kPoolFull, kPreparationFull, kRequestExpired, kStopped, kUidDisabled };

  bool authorizeSerdeCall(serde::CallContext &ctx, const serde::CallContext::ServiceWrapper &service);
  void configureSerdeCall(serde::CallContext &ctx);
  bool registerPreparedRequest(PreparedJob &job);
  void unregisterPreparedRequest(DynamicCoroutinesPool *pool);
  void dispatchRequestPreparation(std::shared_ptr<PreparedJob> job,
                                  serde::CallContext::RequestPreparer prepare,
                                  bool onProcessorThread);
  void preparePooledRequest(std::shared_ptr<PreparedJob> job, serde::CallContext::RequestPreparer prepare);
  CoTask<void> runPreparedRequest(std::shared_ptr<PreparedJob> job);
  void refuseKeyedRequest(PreparedJob &job, KeyedRefuseReason reason);

  serde::Services &serdeServices_;
  CPUExecutorGroup &executor_;
  const Config &config_;
  AccessControlList accessControl_;
  using CoroutinesPoolGetter = std::function<DynamicCoroutinesPool *(const serde::MessagePacket<> &)>;
  CoroutinesPoolGetter coroutinesPoolGetter_{};
  std::atomic<size_t> keyedPreparationPending_{0};
  std::atomic<bool> keyedAdmissionStopped_{false};
  std::mutex keyedPoolsMutex_;
  std::unordered_map<DynamicCoroutinesPool *, KeyedPoolAdmission> keyedPools_;

  constexpr static size_t kStopFlag = 1;
  constexpr static size_t kFrozenTCP = 2;
  constexpr static size_t kFrozenRDMA = 4;
  constexpr static size_t kCountInc = 8;
  // Modified by every request: keep it off the cache lines of the members read on every request.
  alignas(folly::hardware_destructive_interference_size) std::atomic<size_t> flags_{0};
};

}  // namespace hf3fs::net
