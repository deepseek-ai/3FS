#pragma once

#include "common/net/IOWorker.h"
#include "common/net/Transport.h"
#include "common/net/Waiter.h"
#include "common/net/WriteItem.h"
#include "common/net/sync/ConnectionPool.h"
#include "common/serde/ClientContext.h"
#include "common/serde/MessagePacket.h"
#include "common/serde/RequestUserInfo.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"
#include "common/utils/Duration.h"

namespace hf3fs::serde {

class ClientContext {
 public:
  // destAddrs may contain multiple equivalent addresses that all point to the same
  // server; the net layer picks a healthy one and fails over between them.
  ClientContext(net::IOWorker &ioWorker,
                net::AddressList destAddrs,
                const folly::atomic_shared_ptr<const net::CoreRequestOptions> &options)
      : connectionSource_(&ioWorker),
        destAddrs_(std::move(destAddrs)),
        options_(options) {}

  ClientContext(net::sync::ConnectionPool &connectionPool,
                net::AddressList destAddrs,
                const folly::atomic_shared_ptr<const net::CoreRequestOptions> &options)
      : connectionSource_(&connectionPool),
        destAddrs_(std::move(destAddrs)),
        options_(options) {}

  // Bind calls to an existing transport. Optional addresses identify the peer for
  // connection negotiation without acquiring another transport for each RPC.
  ClientContext(const net::TransportPtr &tr, net::AddressList destAddrs = {});

  template <NameWrapper kServiceName,
            NameWrapper kMethodName,
            class Req,
            class Rsp,
            uint16_t ServiceID,
            uint16_t MethodID>
  CoTryTask<Rsp> call(const Req &req,
                      const net::UserRequestOptions *customOptions = nullptr,
                      Timestamp *timestamp = nullptr) {
    auto *mayHaveBeenSent = customOptions ? customOptions->mayHaveBeenSent : nullptr;
    if (mayHaveBeenSent) *mayHaveBeenSent = false;
    auto options = *options_.load(std::memory_order_acquire);
    if (customOptions != nullptr) {
      options.merge(*customOptions);
    }

    net::Waiter::Item item;
    uint64_t uuid = net::Waiter::instance().bind(item);

    Timestamp ts;
    // A UID-scheduled RPC needs its timeout on the wire even when timing metrics are disabled.
    const bool includeTimeout = RequestUserInfo<Req>::kSupported && options.timeout > 0_ns;
    if ((includeTimeout || options.logLongRunningThreshold != 0_ms || options.reportMetrics) && timestamp == nullptr) {
      timestamp = &ts;
    }

    auto startTime = RelativeTime::now();

    MessagePacket packet(req);
    packet.uuid = uuid;
    packet.serviceId = ServiceID;
    packet.methodId = MethodID;
    packet.flags = EssentialFlags::IsReq;
    if (options.compression) {
      packet.flags |= EssentialFlags::UseCompress;
      if (options.compression.payloadOnly) {
        // Ask the server to compress only the response payload (and declare that we can decompress
        // it). Servers unaware of this flag fall back to whole-packet compression (UseCompress).
        packet.flags |= EssentialFlags::CompressPayload;
      }
    }
    if (options.enableRDMAControl) {
      packet.flags |= EssentialFlags::ControlRDMA;
    }
    if (timestamp != nullptr) {
      packet.timestamp = Timestamp{UtcClock::now().time_since_epoch().count()};
      packet.timestamp->timeout = options.timeout.asUs().count();
    }

    auto writeItemResult = net::WriteItem::createMessage(packet, options);
    if (UNLIKELY(!writeItemResult)) {
      net::Waiter::instance().sendFail(uuid);
      co_return makeError(std::move(writeItemResult.error()));
    }
    auto writeItem = std::move(*writeItemResult);
    writeItem->uuid = uuid;
    auto requestLength = writeItem->buf->length();
    if (LIKELY(std::holds_alternative<net::IOWorker *>(connectionSource_))) {
      // Prevent sending to invalid address (0.0.0.0:0)
      if (UNLIKELY(destAddrs_.empty())) {
        net::Waiter::instance().sendFail(uuid);
        co_return MAKE_ERROR_F(RPCCode::kSendFailed, "Try to send to addr 0");
      }

      // Two-phase send: first acquire a ready transport, then send on it.
      // The acquire and response phases intentionally each use the full timeout.
      auto *ioWorker = std::get<net::IOWorker *>(connectionSource_);
      auto acquireResult = co_await ioWorker->acquireTransport(destAddrs_, options.timeout);
      if (UNLIKELY(acquireResult.hasError())) {
        net::Waiter::instance().sendFail(uuid);
        co_return makeError(std::move(acquireResult.error()));
      }
      auto transport = std::move(acquireResult.value());
      if (UNLIKELY(destAddrs_.affinity.required)) {
        auto *ib = transport->ibSocket();
        if (!ib || !ib->device() || !destAddrs_.affinity.allows(ib->device()->id())) {
          net::Waiter::instance().sendFail(uuid);
          co_return makeError(RPCCode::kIBDeviceNotFound, "transport has no registered local HCA");
        }
      }
      // Once handed off, concurrent writers may already have taken the request
      // even if send() returns a failure list. Never downgrade this observation.
      if (mayHaveBeenSent) *mayHaveBeenSent = true;
      auto failList = transport->send(net::WriteList(std::move(writeItem)));
      if (UNLIKELY(failList.has_value())) {
        // Transport was invalidated right after acquire — send failed.
        net::Waiter::instance().sendFail(uuid);
        if (destAddrs_.affinity.required && options.closeTransportOnTimeout) {
          co_await folly::coro::co_withCancellation(folly::CancellationToken{}, transport->closeIB());
        }
        co_return makeError(Status(RPCCode::kSendFailed, "transport invalidated after acquire"));
      }
    } else if (std::holds_alternative<net::Transport *>(connectionSource_)) {
      if (mayHaveBeenSent) *mayHaveBeenSent = true;
      std::get<net::Transport *>(connectionSource_)->send(net::WriteList(std::move(writeItem)));
    } else {
      net::Waiter::instance().sendFail(uuid);
      co_return MAKE_ERROR_F(StatusCode::kFoundBug,
                             "Sync client call async method: service id {}, method id {}",
                             ServiceID,
                             MethodID);
    }

    net::Waiter::instance().schedule(uuid, options.timeout);
    co_await item.baton;

    auto elapsed = RelativeTime::now() - startTime;
    if (options.timeout + 100_ms <= elapsed) {
      static const auto methodName = fmt::format("{}::{}",
                                                 static_cast<std::string_view>(kServiceName),
                                                 static_cast<std::string_view>(kMethodName));
      static const auto tags = monitor::TagSet::create(monitor::TagKey::kInstance, methodName);
      reportClientStuck(tags, elapsed - options.timeout);
    }

    if (UNLIKELY(!item.status)) {
      bool fence = destAddrs_.affinity.required && options.closeTransportOnTimeout;
      if ((item.status.code() == RPCCode::kTimeout || fence) &&
          std::holds_alternative<net::IOWorker *>(connectionSource_)) {
        // Since we acquire a ready connection before sending, a timeout here
        // means the server is genuinely unresponsive. Close the transport and
        // check connections to clean up any broken state.
        auto *ioWorker = std::get<net::IOWorker *>(connectionSource_);
        auto checkAddr = item.transport ? item.transport->serverAddr() : destAddrs_.front();
        if (!item.transport) {
          XLOGF(INFO, "req timeout but no transport");
        } else if (options.closeTransportOnTimeout) {
          XLOGF(INFO, "req timeout and close transport {}", fmt::ptr(item.transport.get()));
          // closeIB() invalidates the transport with reason kError, so tryToCleanUp
          // also marks the RDMA path (remote NIC) as failed and reconnects prefer
          // another NIC; no explicit path marking is needed here.
          co_await folly::coro::co_withCancellation(folly::CancellationToken{}, item.transport->closeIB());
          // Deprioritize this address so that subsequent acquires of a multi-address
          // endpoint prefer a sibling address of the same server.
          ioWorker->markAddressFailure(checkAddr);
        } else {
          // Two-sided message RPC: keep the transport to avoid reconnect storms against a
          // busy server. A dead QP is still detected by the liveness probe below.
          XLOGF(INFO, "req timeout and keep transport {}", fmt::ptr(item.transport.get()));
        }
        if (item.transport && !item.transport->endpoint().empty()) {
          ioWorker->checkConnections(item.transport->endpoint(), Duration::zero());
        } else {
          // Without an outgoing endpoint identity, retain address-based checking.
          ioWorker->checkConnections(checkAddr, Duration::zero());
        }
      }
      co_return makeError(std::move(item.status));
    }

    // The payload may be compressed on its own (payload-only compression, see
    // EssentialFlags::CompressPayload). Decompress it into a local buffer before deserialization;
    // the buffer must outlive the deserialized response for the same reason `item.buf` does.
    std::string_view payload = item.packet.payload;
    std::string decompressedPayload;
    if (UNLIKELY(item.packet.compressPayload())) {
      auto decompressResult = decompressPayload(payload, decompressedPayload);
      if (UNLIKELY(!decompressResult)) {
        XLOGF(ERR, "decompress rsp payload error: {}", decompressResult.error());
        if (item.transport) {
          item.transport->invalidate();
        }
        co_return makeError(std::move(decompressResult.error()));
      }
      payload = decompressedPayload;
    }

    Result<Rsp> rsp = makeError(StatusCode::kUnknown);
    auto deserializeResult = serde::deserialize(rsp, payload);
    if (UNLIKELY(!deserializeResult)) {
      XLOGF(ERR, "deserialize rsp error: {}", deserializeResult.error());
      if (item.transport) {
        item.transport->invalidate();
      }
      co_return makeError(std::move(deserializeResult.error()));
    }
    if (timestamp != nullptr && item.packet.timestamp.has_value()) {
      *timestamp = *item.packet.timestamp;
      timestamp->clientWaked = UtcClock::now().time_since_epoch().count();
    }
    if (options.logLongRunningThreshold != 0_ms && timestamp->totalLatency() >= options.logLongRunningThreshold) {
      XLOGF(WARNING,
            "req takes too long, total {}, server {}, network {}, queue {}\ndetails {}",
            timestamp->totalLatency(),
            timestamp->serverLatency(),
            timestamp->networkLatency(),
            timestamp->queueLatency(),
            serde::toJsonString(*timestamp));
    }
    if (timestamp && options.reportMetrics) {
      static const auto methodName = fmt::format("{}::{}",
                                                 static_cast<std::string_view>(kServiceName),
                                                 static_cast<std::string_view>(kMethodName));
      static const auto tags = monitor::TagSet::create(monitor::TagKey::kInstance, methodName);
      reportMetrics(tags, timestamp, requestLength, item.buf->length());
    }
    co_return rsp;
  }

  template <NameWrapper kServiceName,
            NameWrapper kMethodName,
            class Req,
            class Rsp,
            uint16_t ServiceID,
            uint16_t MethodID>
  Result<Rsp> callSync(const Req &req,
                       const net::UserRequestOptions *customOptions = nullptr,
                       Timestamp *timestamp = nullptr) {
    auto options = *options_.load(std::memory_order_acquire);
    if (customOptions != nullptr) {
      options.merge(*customOptions);
    }

    Timestamp ts;
    const bool includeTimeout = RequestUserInfo<Req>::kSupported && options.timeout > 0_ns;
    if ((includeTimeout || options.logLongRunningThreshold != 0_ms || options.reportMetrics) && timestamp == nullptr) {
      timestamp = &ts;
    }

    auto startTime = RelativeTime::now();

    MessagePacket packet(req);
    packet.serviceId = ServiceID;
    packet.methodId = MethodID;
    packet.flags = EssentialFlags::IsReq;
    if (timestamp != nullptr) {
      packet.timestamp = Timestamp{UtcClock::now().time_since_epoch().count()};
      packet.timestamp->timeout = options.timeout.asUs().count();
    }
    auto buff = net::SerdeBuffer::create<MessagePacket<Req>, net::SystemAllocator<>>(packet, options);
    RETURN_ON_ERROR(buff);

    // acquire connection.
    if (UNLIKELY(!std::holds_alternative<net::sync::ConnectionPool *>(connectionSource_))) {
      return makeError(RPCCode::kConnectFailed);
    }
    // The sync client always uses the first address in canonical order.
    auto connectionPool = std::get<net::sync::ConnectionPool *>(connectionSource_);
    auto acquireConnectionResult = connectionPool->acquire(destAddrs_.front());
    if (UNLIKELY(!acquireConnectionResult)) {
      return makeError(RPCCode::kConnectFailed);
    }

    auto conn = std::move(acquireConnectionResult.value());
    RETURN_AND_LOG_ON_ERROR(conn->sendSync((*buff)->buff(), (*buff)->length(), startTime, options.timeout));

    net::MessageHeader header;
    RETURN_AND_LOG_ON_ERROR(
        conn->recvSync(folly::MutableByteRange{reinterpret_cast<uint8_t *>(&header), net::kMessageHeaderSize},
                       startTime,
                       options.timeout));
    auto rspBuff = net::IOBuf::createCombined(header.size);
    rspBuff->append(header.size);
    RETURN_AND_LOG_ON_ERROR(
        conn->recvSync(folly::MutableByteRange{rspBuff->writableData(), header.size}, startTime, options.timeout));

    MessagePacket recv;
    RETURN_AND_LOG_ON_ERROR(
        serde::deserialize(recv, std::string_view(reinterpret_cast<const char *>(rspBuff->buffer()), header.size)));

    std::string_view payload = recv.payload;
    std::string decompressedPayload;
    if (UNLIKELY(recv.compressPayload())) {
      RETURN_AND_LOG_ON_ERROR(decompressPayload(payload, decompressedPayload));
      payload = decompressedPayload;
    }

    Result<Rsp> rsp = makeError(StatusCode::kUnknown);
    RETURN_AND_LOG_ON_ERROR(serde::deserialize(rsp, payload));
    if (timestamp != nullptr && recv.timestamp.has_value()) {
      *timestamp = *recv.timestamp;
      timestamp->clientWaked = UtcClock::now().time_since_epoch().count();
    }
    connectionPool->restore(destAddrs_.front(), std::move(conn));
    return rsp;
  }

  // Return the first address of the endpoint in canonical order.
  net::Address addr() const { return destAddrs_.front(); }

  // Return all equivalent addresses of the endpoint.
  const net::AddressList &addrs() const { return destAddrs_; }

 private:
  // Decompress a payload-only-compressed response payload (see EssentialFlags::CompressPayload) into
  // `out`. Returns an error if the compressed bytes are corrupted.
  static Result<Void> decompressPayload(std::string_view payload, std::string &out);

  static void reportMetrics(const monitor::TagSet &tags, Timestamp *ts, uint64_t requestSize, uint64_t responseSize);

  static void reportClientStuck(const monitor::TagSet &tags, Duration duration);

  std::variant<net::IOWorker *, net::sync::ConnectionPool *, net::Transport *> connectionSource_;
  net::AddressList destAddrs_{};
  const folly::atomic_shared_ptr<const net::CoreRequestOptions> &options_;
};

}  // namespace hf3fs::serde
