#pragma once

#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <optional>
#include <utility>

#include "common/net/AccessControlList.h"
#include "common/net/Transport.h"
#include "common/net/ib/IBSocket.h"
#include "common/serde/MessagePacket.h"
#include "common/serde/RequestUserInfo.h"
#include "common/serde/Service.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Size.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Tracing.h"
#include "common/utils/VersionInfo.h"
#include "common/utils/ZSTD.h"

namespace hf3fs::serde {

class CallContext {
 public:
  using MethodType = CoTask<void> (CallContext::*)();
  using OnErrorType = Status (CallContext::*)(Status);
  struct PreparedRequest {
    std::optional<uint32_t> uid;
    std::unique_ptr<void, void (*)(void *)> request;
  };
  using RequestPreparer = std::optional<PreparedRequest> (*)(CallContext &);
  struct Method {
    MethodType handler = &CallContext::invalidId;
    RequestPreparer prepare = nullptr;
  };
  struct ServiceWrapper {
    using MethodGetter = const Method &(*)(uint16_t);
    using AccessChecker = MethodAccess (*)(uint16_t);
    using DynamicChecker = MethodAccess (*)(void *, uint16_t, const void *);
    MethodGetter getter = &CallContext::invalidServiceId;
    // false = the service opted out with `kAccessControl = false` and bypasses the
    // peer-IP whitelist entirely, even for kDenied peers (e.g. IBConnect: connection
    // setup must always succeed; the RPCs running over the established connection are
    // still checked, with the GID IP available on RDMA transports). Defaults to true
    // so unknown service ids stay subject to the whitelist.
    bool accessControl = true;
    // Method-level classification table; nullptr only for unknown service ids (treated
    // as Read; the kDenied check above still applies).
    AccessChecker access = nullptr;
    // Request-level checker for dynamic methods (optional, only used for Dynamic
    // methods called by non-admin peers): returns the access level the deserialized
    // request requires.
    DynamicChecker dynamicAccess = nullptr;
    OnErrorType onError = &CallContext::serviceOnError;
    void *object = nullptr;
    std::shared_ptr<void *> alive = nullptr;
  };

  // `receivedAt` is the steady-clock time at which the request was received by the server
  // (defaults to now for contexts created right at receive time, e.g. refusals and HTTP).
  // A steady clock is used for expiry decisions so they are immune to both client/server
  // clock skew and realtime (UtcClock) jumps.
  CallContext(MessagePacket<> &packet,
              net::TransportPtr tr,
              ServiceWrapper &service,
              RelativeTime receivedAt = RelativeTime::now())
      : packet_(packet),
        tr_(std::move(tr)),
        service_(service),
        receivedAt_(receivedAt) {}

  const auto &packet() { return packet_; }
  auto &transport() const { return tr_; }
  auto &responseOptions() { return responseOptions_; }
  void setPreparedRequest(const PreparedRequest &request) { preparedRequest_ = request.request.get(); }
  std::string peer() { return LIKELY(tr_ != nullptr) ? tr_->peerIP().str() : std::string{"null"}; }

  // Whether this call is served over HTTP. On the HTTP path the response is produced by the caller
  // (the returned Result<Rsp> is serialized to JSON), NOT by writing to the transport. Methods that
  // would otherwise write the response themselves (e.g. via writeSerializedResponse) must not do so
  // for HTTP requests.
  bool isHttp() const { return isHttp_; }
  void setHttp(bool v) { isHttp_ = v; }

  // Steady-clock time elapsed since the server received this request.
  Duration elapsedSinceReceived() const { return RelativeTime::now() - receivedAt_; }

  // Whether the client-side timeout budget of this request already elapsed on the server.
  // Business methods may poll this to abandon work whose result nobody is waiting for anymore.
  // Always false when the request carries no Timestamp (the client declared no timeout budget).
  bool isExpired() const {
    return packet_.timestamp && packet_.timestamp->timeout > 0 &&
           elapsedSinceReceived().asUs().count() >= packet_.timestamp->timeout;
  }

  std::optional<Duration> remainingTime() const {
    if (!packet_.timestamp || packet_.timestamp->timeout <= 0) {
      return std::nullopt;
    }
    auto timeout = Duration(std::chrono::microseconds(packet_.timestamp->timeout));
    return std::max(Duration::zero(), timeout - elapsedSinceReceived());
  }

  // When set, call<F>() refuses an already-expired request with RPCCode::kRequestExpired right
  // before invoking the service method (as late as possible, so the decision uses the freshest
  // clock reading). Set by net::Processor from its `reject_expired_requests` config.
  void setRejectExpired(bool v) { rejectExpired_ = v; }

  // Access level of the current connection's peer IP (set by Processor at the
  // request entry, used for access control).
  void setPeerAccessLevel(net::AccessLevel level) { peerAccessLevel_ = level; }
  net::AccessLevel peerAccessLevel() const { return peerAccessLevel_; }

  // Request-level access control shared by the serde and HTTP paths: for a Dynamic
  // method called by a non-admin peer, ask the service's dynamicAccess checker (after
  // deserialization) which access level this particular request requires, and match
  // it against the peer's level. Returns Void{} when the request is allowed, or the
  // denial error.
  Result<Void> checkDynamicRequest(uint16_t methodId, const void *req) const {
    if (peerAccessLevel_ == net::AccessLevel::kAdmin || service_.dynamicAccess == nullptr ||
        service_.access == nullptr || service_.access(methodId) != MethodAccess::Dynamic) {
      return Void{};
    }
    switch (service_.dynamicAccess(service_.object, methodId, req)) {
      case MethodAccess::Read:
        return Void{};
      case MethodAccess::Write:
        if (peerAccessLevel_ != net::AccessLevel::kRO) {
          return Void{};
        }
        return makeError(
            StatusCode::kReadOnlyMode,
            fmt::format("Access control: read-only peer denied write request {}.{}", packet_.serviceId, methodId));
      case MethodAccess::Admin:
      default:
        // Admin — or anything unexpected (fail closed): only the admin whitelist may
        // issue this request, and the peer is not admin here.
        return makeError(
            StatusCode::kAccessDenied,
            fmt::format("Access control: non-admin peer denied admin request {}.{}", packet_.serviceId, methodId));
    }
  }

  CoTask<void> handle() {
    auto method = service_.getter(packet_.methodId).handler;
    co_await (this->*method)();
  }

  CoTask<void> invalidId() {
    XLOGF(INFO, "method {}:{} not found!", packet_.serviceId, packet_.methodId);
    onError(makeError(RPCCode::kInvalidMethodID));
    co_return;
  }

  template <class F>
  static constexpr Method bindMethod() {
    Method method{.handler = &CallContext::call<F>};
    if constexpr (RequestUserInfo<typename F::ReqType>::kSupported) {
      method.prepare = &CallContext::prepareRequest<F>;
    }
    return method;
  }

  template <class F>
  CoTask<void> call() {
    if (packet_.timestamp) {
      packet_.timestamp->serverWaked = UtcClock::now().time_since_epoch().count();
    }
    std::optional<typename F::ReqType> decoded;
    auto *request = static_cast<typename F::ReqType *>(preparedRequest_);
    if (request == nullptr) {
      decoded.emplace();
      auto deserializeResult = serde::deserialize(*decoded, packet_.payload);
      if (UNLIKELY(!deserializeResult)) {
        onDeserializeFailed();
        co_return;
      }
      request = &*decoded;
    }
    auto &req = *request;

    // Request-level access control: for Dynamic methods called by non-admin peers,
    // decide the required access level after deserialization.
    if (auto res = checkDynamicRequest(F::id, &req); UNLIKELY(!res)) {
      onError(makeError(std::move(res.error())));
      co_return;
    }

    // Refuse an already-expired request at the last possible moment (right before invoking the
    // method): the client has given up on it, so processing it would be wasted work.
    if (UNLIKELY(rejectExpired_ && isExpired())) {
      onExpired();
      co_return;
    }

    // call method.
    auto obj = reinterpret_cast<typename F::Object *>(service_.object);
    auto result = co_await folly::coro::co_awaitTry((obj->*F::method)(*this, req));
    if (UNLIKELY(result.hasException())) {
      XLOGF(FATAL,
            "Processor has exception: {}, request {}:{} {}",
            result.exception().what(),
            packet_.serviceId,
            packet_.methodId,
            serde::toJsonString(req));
      co_return;
    }
    if (packet_.timestamp) {
      packet_.timestamp->serverProcessed = UtcClock::now().time_since_epoch().count();
    }
    // The method may have already written the response itself (e.g. via writeSerializedResponse for a
    // cached/pre-serialized payload). In that case skip the normal response path.
    if (!responded_) {
      makeResponse(result.value());
    }
    co_return;
  }

  void onError(folly::Unexpected<Status> &&status) {
    makeResponse(Result<Void>(makeError((this->*service_.onError)(std::move(status.error())))));
  }

  Status serviceOnError(Status status) { return status; }

  template <class Object, auto Method>
  Status customOnError(Status status) {
    auto obj = reinterpret_cast<Object *>(service_.object);
    return (obj->*Method)(std::move(status));
  }

  void onDeserializeFailed();

  // Reply with RPCCode::kRequestExpired (deliberately distinct from the client-generated
  // kTimeout) without invoking the service method.
  void onExpired();

  tracing::Points &tracingPoints() { return tracingPoints_; }

  class RDMATransmission {
   public:
    RDMATransmission(CallContext &ctx, ibv_wr_opcode opcode)
        : ctx_(ctx),
          batch_(ctx_.tr_->ibSocket(), opcode) {}

    Result<Void> add(const net::RDMARemoteBuf &remoteBuf, net::RDMABuf localBuf) {
      return batch_.add(remoteBuf, localBuf);
    }

    Result<Void> add(net::RDMARemoteBuf remoteBuf, std::span<net::RDMABuf> localBufs) {
      return batch_.add(std::move(remoteBuf), localBufs);
    }

    CoTask<void> applyTransmission(Duration timeout);

    // See net::IBSocket::RDMAReqBatch::post for the timeout semantics.
    CoTryTask<void> post(Duration timeout = Duration::zero()) { return batch_.post(timeout); }

    size_t totalBytes() const { return batch_.totalBytes(); }

   private:
    CallContext &ctx_;
    net::IBSocket::RDMAReqBatch batch_;
  };

  RDMATransmission readTransmission() { return RDMATransmission{*this, IBV_WR_RDMA_READ}; }
  RDMATransmission writeTransmission() { return RDMATransmission{*this, IBV_WR_RDMA_WRITE}; }

  // Write a response whose payload has already been serialized into binary bytes. `payloadBytes` must
  // be exactly the binary serialization of the response object (e.g. serde::serialize(Result<Rsp>)),
  // i.e. the content the normal payload table holds. The per-request packet header (uuid/timestamp/
  // version/...) is still built fresh here, and the whole packet is compressed as usual on the wire
  // (unless the client asked for payload-only compression, in which case the packet is sent as is).
  //
  // After this call the framework will NOT additionally send a response for this request. Intended for
  // cached/pre-serialized payloads (see RoutingInfoSerdeCache).
  void writeSerializedResponse(std::string_view payloadBytes) {
    sendResponse(RawPayload{payloadBytes}, /*payloadCompressed=*/false);
    responded_ = true;
  }

  // Write a response whose payload bytes are the ZSTD-compressed binary serialization of the response
  // object. Only valid when the client asked for payload-only compression (it sent the
  // EssentialFlags::CompressPayload flag, i.e. responseOptions().compression.payloadOnly is set): the
  // response carries the CompressPayload flag so the client decompresses the payload before
  // deserializing it. Intended for cached pre-compressed payloads (see RoutingInfoSerdeCache), which
  // removes the per-request compression cost entirely.
  //
  // After this call the framework will NOT additionally send a response for this request.
  void writeCompressedPayloadResponse(std::string_view compressedPayloadBytes) {
    sendResponse(RawPayload{compressedPayloadBytes}, /*payloadCompressed=*/true);
    responded_ = true;
  }

 private:
  static const Method &invalidServiceId(uint16_t) {
    static constexpr Method invalid;
    return invalid;
  }

  void makeResponse(const auto &payload) {
    const auto &compression = responseOptions_.compression;
    if (compression.payloadOnly && compression) {
      makePayloadCompressedResponse(payload);
    } else {
      sendResponse(payload, /*payloadCompressed=*/false);
    }
  }

  // Payload-only compression path: serialize the response object (exactly the content that
  // PointerWrapper<T> would emit inside the payload table), compress it when it reaches the
  // configured threshold, and splice the bytes into the packet as a RawPayload. The packet itself is
  // never compressed in this mode (see sendResponse).
  void makePayloadCompressedResponse(const auto &payload) {
    std::string bytes;
    if (responseOptions_.largeObjectSerialization) {
      // Pre-size the buffer to serialize large objects without reallocation.
      auto length = serde::serializeLength(payload);
      bytes.resize(length);
      serde::serializeToUserBuffer(payload, reinterpret_cast<uint8_t *>(bytes.data()), length);
    } else {
      bytes = serde::serialize(payload);
    }
    if (responseOptions_.compression.enable(bytes.size())) {
      auto bound = ZSTD_compressBound(bytes.size());
      std::string compressed;
      compressed.resize(bound);
      auto ret =
          ZSTD_compress(compressed.data(), bound, bytes.data(), bytes.size(), responseOptions_.compression.level);
      if (LIKELY(!ZSTD_isError(ret))) {
        compressed.resize(ret);
        sendResponse(RawPayload{compressed}, /*payloadCompressed=*/true);
        return;
      }
      XLOGF(WARNING, "compress response payload failed: {}", ZSTD_getErrorName(ret));
    }
    sendResponse(RawPayload{bytes}, /*payloadCompressed=*/false);
  }

  Result<net::WriteItemPtr> makeResponseItem(const auto &payload, bool payloadCompressed) {
    MessagePacket send(payload);
    send.uuid = packet_.uuid;
    send.serviceId = packet_.serviceId;
    send.methodId = packet_.methodId;
    send.flags = payloadCompressed ? EssentialFlags::CompressPayload : 0;
    send.version = packet_.version;
    send.timestamp = packet_.timestamp;
    auto options = responseOptions_;
    if (payloadCompressed || options.compression.payloadOnly) {
      // In payload-only mode the payload is either already compressed or was judged not worth
      // compressing; never compress the whole packet again.
      options.compression = {};
    }
    return net::WriteItem::createMessage(send, options);
  }

  void sendResponse(const auto &payload, bool payloadCompressed) {
    auto item = makeResponseItem(payload, payloadCompressed);
    if (UNLIKELY(!item)) {
      Result<Void> error = makeError(std::move(item.error()));
      item = makeResponseItem(error, false);
      if (UNLIKELY(!item)) {
        XLOGF(ERR, "Failed to serialize RPC error response: {}", item.error());
        tr_->invalidate();
        return;
      }
    }
    tr_->send(net::WriteList(std::move(*item)));
  }

 private:
  template <class F>
  static std::optional<PreparedRequest> prepareRequest(CallContext &ctx) {
    using Request = typename F::ReqType;
    auto request = std::make_unique<Request>();
    if (auto result = serde::deserialize(*request, ctx.packet().payload); UNLIKELY(!result)) {
      ctx.onDeserializeFailed();
      return std::nullopt;
    }
    if (auto result = ctx.checkDynamicRequest(F::id, request.get()); UNLIKELY(!result)) {
      ctx.onError(makeError(std::move(result.error())));
      return std::nullopt;
    }
    auto uid = requestUserUid(*request);
    return PreparedRequest{uid, {request.release(), [](void *value) { delete static_cast<Request *>(value); }}};
  }

  MessagePacket<> &packet_;
  net::TransportPtr tr_;
  ServiceWrapper &service_;

  net::AccessLevel peerAccessLevel_ = net::AccessLevel::kAdmin;  // unrestricted by default
  net::CoreRequestOptions responseOptions_;
  tracing::Points tracingPoints_;
  RelativeTime receivedAt_;
  void *preparedRequest_ = nullptr;
  bool rejectExpired_ = false;
  bool responded_ = false;
  bool isHttp_ = false;
};

}  // namespace hf3fs::serde
