#include "common/net/Transport.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/SharedPromise.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/coro/Timeout.h>
#include <folly/logging/xlog.h>
#include <iostream>
#include <memory>
#include <random>
#include <thread>

#include "common/monitor/Recorder.h"
#include "common/net/IOWorker.h"
#include "common/net/MessageHeader.h"
#include "common/net/Socket.h"
#include "common/net/Waiter.h"
#include "common/net/WriteItem.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"
#include "common/net/tcp/TcpSocket.h"
#include "common/serde/ClientContext.h"
#include "common/utils/Address.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Size.h"

namespace hf3fs::net {
namespace {

constexpr uint32_t kInvalidatedFlag = 1u << 0u;       // Bit 0
constexpr uint32_t kReadAvailableFlag = 1u << 1u;     // Bit 1
constexpr uint32_t kReadNewWakedFlag = 1u << 2u;      // Bit 2
constexpr uint32_t kWriteAvailableFlag = 1u << 3u;    // Bit 3
constexpr uint32_t kWriteNewWakedFlag = 1u << 4u;     // Bit 4
constexpr uint32_t kWriteHasMsgFlag = 1u << 5u;       // Bit 5
constexpr uint32_t kWriteNewMsgFlag = 1u << 6u;       // Bit 6
constexpr uint32_t kLastReadFinished = 1u << 7u;      // Bit 7
constexpr uint32_t kLastWriteFinished = 1u << 8u;     // Bit 8
constexpr uint32_t kHttpReadPaused = 1u << 9u;        // Bit 9
constexpr uint32_t kHttpResponsePending = 1u << 10u;  // Bit 10
constexpr uint32_t kHttpCloseAfterWrite = 1u << 11u;  // Bit 11

monitor::CountRecorder readCPUTime{"common_net_read_cpu_time"};
monitor::CountRecorder doWriteCPUTime{"common_net_do_write_cpu_time"};
monitor::CountRecorder writeAllCPUTime{"common_net_write_all_cpu_time"};
monitor::CountRecorder readBytes{"common_net_read_bytes"};
monitor::CountRecorder writeBytes{"common_net_write_bytes"};
monitor::DistributionRecorder batchReadSize{"common_net_batch_read_size"};
monitor::DistributionRecorder batchWriteSize{"common_net_batch_write_size"};

}  // namespace

struct Transport::RDMAReadiness {
  void signal(status_code_t code) {
    if (!signaled.exchange(true, std::memory_order_acq_rel)) {
      completion.setValue(code);
    }
  }

  std::atomic<bool> signaled{false};
  folly::coro::SharedPromise<status_code_t> completion;
};

Transport::Transport(std::unique_ptr<Socket> socket, IOWorker &io_worker, Address serverAddr, AddressList endpoint)
    : socket_(std::move(socket)),
      ioWorker_(io_worker),
      connExector_(io_worker.connExecutorWeak()),
      serverAddr_(serverAddr),
      endpoint_(endpoint.empty() ? AddressList(serverAddr) : std::move(endpoint)) {}

Transport::~Transport() {
  if (auto eventLoop = eventLoop_.lock()) {
    eventLoop->remove(this);
  }
  if (isRDMA()) {
    IBManager::close(IBSocket::Ptr(dynamic_cast<IBSocket *>(socket_.release())));
    auto exec = connExector_.lock();
  } else {
    dynamic_cast<TcpSocket *>(socket_.get())->close();
  }
}

TransportPtr Transport::create(std::unique_ptr<Socket> socket, IOWorker &io_worker, Address::Type addrType) {
  return enable_shared_from_this::create(std::move(socket), io_worker, Address{0, 0, addrType});
}

std::shared_ptr<Transport> Transport::create(Address addr, IOWorker &io_worker, AddressList endpoint) {
  if (addr.isTCP()) {
    return enable_shared_from_this::create(std::make_unique<TcpSocket>(), io_worker, addr, std::move(endpoint));
  } else if (addr.isRDMA()) {
    return enable_shared_from_this::create(std::make_unique<IBSocket>(io_worker.config_.ibsocket()),
                                           io_worker,
                                           addr,
                                           std::move(endpoint));
  }
  return nullptr;
}

CoTryTask<void> Transport::connect(Address addr,
                                   Duration timeout,
                                   IBSocketRuntime &runtime,
                                   uint32_t slot,
                                   bool *rdmaSetupStarted,
                                   RDMAConnectHistory *history,
                                   RDMAPathPreference preference,
                                   bool trackConnectRPCTimeouts) {
  if (rdmaSetupStarted) {
    *rdmaSetupStarted = false;
  }
  if (addr.isRDMA()) {
    auto tcpAddr = Address(addr.ip, addr.port, Address::TCP);
    auto ibSocket = dynamic_cast<IBSocket *>(socket_.get());
    if (endpoint_.size() > 1) {
      if (!IBManager::initialized()) {
        co_return makeError(RPCCode::kIBDeviceNotInitialized);
      }
      // One negotiation address gets one failover slice. Acquire TCP once and
      // bind both RDMA RPCs to it, so acquire/response phases cannot each restart
      // that timeout and prevent the next address from being tried.
      const auto deadline = RelativeTime::now() + timeout;
      auto tcpTransport = co_await ioWorker_.acquireTransport(tcpAddr, timeout);
      CO_RETURN_ON_ERROR(tcpTransport);
      auto remaining = deadline - RelativeTime::now();
      if (remaining <= Duration::zero()) {
        co_return makeError(RPCCode::kConnectTimeout, "RDMA negotiation timeout after TCP acquisition");
      }
      auto tcpCtx = serde::ClientContext(*tcpTransport, tcpAddr);
      co_return co_await ibSocket->connect(tcpCtx,
                                           remaining,
                                           runtime,
                                           slot,
                                           endpoint_,
                                           rdmaSetupStarted,
                                           ioWorker_.config_.rdma_connect_timeout(),
                                           history,
                                           preference,
                                           trackConnectRPCTimeouts);
    }
    static const folly::atomic_shared_ptr<const CoreRequestOptions> connectOptions{
        std::make_shared<CoreRequestOptions>()};
    auto tcpCtx = serde::ClientContext(ioWorker_, tcpAddr, connectOptions);
    co_return co_await ibSocket->connect(tcpCtx,
                                         timeout,
                                         runtime,
                                         slot,
                                         endpoint_,
                                         rdmaSetupStarted,
                                         Duration::zero(),
                                         history,
                                         preference,
                                         trackConnectRPCTimeouts);
  } else if (addr.isTCP()) {
    auto tcpSocket = dynamic_cast<TcpSocket *>(socket_.get());
    co_return co_await tcpSocket->connect(addr, timeout);
  } else {
    co_return makeError(StatusCode::kNotImplemented);
  }
}

void Transport::deferPathFailureAttribution() {
  rdmaReadiness_ = std::make_unique<RDMAReadiness>();
  closeReason_.store(CloseReason::kDeferred, std::memory_order_release);
}

CoTryTask<void> Transport::waitForRDMAReady(Duration timeout) {
  auto self = shared_from_this();
  auto *ib = self->ibSocket();
  if (!ib || !self->rdmaReadiness_) {
    co_return makeError(StatusCode::kInvalidArg, "transport was not prepared for RDMA readiness");
  }
  if (timeout <= Duration::zero()) {
    co_return makeError(RPCCode::kConnectTimeout, "RDMA handshake timed out");
  }

  auto future = self->rdmaReadiness_->completion.getFuture();
  auto result = co_await folly::coro::co_awaitTry(folly::coro::timeout(std::move(future), timeout.asUs()));
  if (result.hasException<folly::FutureTimeout>()) {
    co_return makeError(RPCCode::kConnectTimeout, "RDMA handshake timed out");
  }
  if (result.hasException<OperationCancelled>()) {
    co_return makeError(StatusCode::kInterrupted, "RDMA handshake interrupted");
  }
  if (result.hasException()) {
    co_return makeError(RPCCode::kConnectFailed, result.exception().what().toStdString());
  }
  if (*result != StatusCode::kOK) {
    co_return makeError(*result, "RDMA handshake failed");
  }
  if (self->invalidated() || !ib->ready()) {
    co_return makeError(RPCCode::kSocketClosed, "RDMA transport closed during handshake");
  }
  co_return Void{};
}

bool Transport::enablePathFailureAttribution() {
  auto expected = CloseReason::kDeferred;
  return closeReason_.compare_exchange_strong(expected, CloseReason::kNone, std::memory_order_acq_rel);
}

std::optional<WriteList> Transport::send(WriteList list) { return sendImpl(std::move(list), 0); }

void Transport::sendHttpResponse(std::string response, bool keepAlive) {
  sendImpl(WriteList(WriteItem::createRaw(std::move(response))),
           kHttpResponsePending | (keepAlive ? 0 : kHttpCloseAfterWrite));
}

std::optional<WriteList> Transport::sendImpl(WriteList list, uint32_t extraFlags) {
  list.setTransport(shared_from_this());
  if (list.empty()) {
    return std::nullopt;
  }
  mpscWriteList_.add(std::move(list));

  // This is the first write item. Try to start a write task.
  auto flags = flags_.fetch_or(kWriteHasMsgFlag | kWriteNewMsgFlag | extraFlags);
  if ((flags & (kInvalidatedFlag | kWriteHasMsgFlag)) == 0 && (flags & kWriteAvailableFlag) != 0) {
    ioWorker_.startWriteTask(this, false);
  } else if (UNLIKELY(flags & kInvalidatedFlag)) {
    return mpscWriteList_.takeOut().extractForRetry();
  }
  return std::nullopt;
}

void Transport::resumeHttpRead() {
  // The HTTP read task keeps kReadAvailableFlag while waiting for its response.
  // Only one of response completion and invalidation may claim that read slot.
  auto flags = flags_.fetch_and(~kHttpReadPaused);
  if (flags & kHttpReadPaused) {
    ioWorker_.startReadTask(this, invalidated(), false);
  }
}

void Transport::invalidate(bool logError /* = true */) {
  auto expected = closeReason_.load(std::memory_order_acquire);
  while (expected == CloseReason::kNone || expected == CloseReason::kDeferred) {
    auto reason = CloseReason::kAdministrative;
    if (logError) {
      reason = expected == CloseReason::kDeferred ? CloseReason::kUnpublishedError : CloseReason::kError;
    }
    if (closeReason_.compare_exchange_weak(expected, reason, std::memory_order_acq_rel)) {
      break;
    }
  }
  // mask a invalidated flag and try to start a write task with error mark.
  auto flags = flags_.fetch_or(kInvalidatedFlag | kReadAvailableFlag | kWriteAvailableFlag | kWriteHasMsgFlag);
  if ((flags & kInvalidatedFlag) == 0) {
    ioWorker_.remove(shared_from_this());
    if (rdmaReadiness_) {
      rdmaReadiness_->signal(RPCCode::kSocketClosed);
    }
  }
  // if no read task is executing, start one.
  if (flags & kHttpReadPaused) {
    resumeHttpRead();
  } else if ((flags & kReadAvailableFlag) == 0) {
    ioWorker_.startReadTask(this, true, logError);
  }
  // if no write task is executing, start one.
  if ((flags & kWriteAvailableFlag) == 0 || (flags & kWriteHasMsgFlag) == 0) {
    ioWorker_.startWriteTask(this, true, logError);
  }
}

bool Transport::invalidated() const { return flags_ & kInvalidatedFlag; }

CoTask<void> Transport::closeIB() {
  if (isRDMA()) {
    sCloseIBCount_.fetch_add(1, std::memory_order_relaxed);
    invalidate();
    XLOGF(DBG, "Wait ib socket {} last read/write finished begin", fmt::ptr(socket_.get()));
    co_await lastReadAndWriteFinished_;
    XLOGF(DBG, "Wait ib socket {} last read/write finished end", fmt::ptr(socket_.get()));
    auto *ib = ibSocket();
    if (endpoint_.affinity.required) {
      // A late one-sided operation must not reach a reused GPU slice. Never
      // report the timeout to the owner while the old QP can still accept it.
      while (ib->forceQpError() != 0) {
        co_await folly::coro::sleep(std::chrono::milliseconds(100));
      }
    } else {
      co_await ib->close();
    }
  }
}

Result<Void> Transport::getPeerCredentials() {
  if (!serverAddr_.isUNIX()) {
    // skip if it is not a UNIX domain socket.
    return Void{};
  }

  struct ucred credentials {};
  socklen_t len = sizeof(credentials);
  int ret = ::getsockopt(socket_->fd(), SOL_SOCKET, SO_PEERCRED, &credentials, &len);
  if (UNLIKELY(ret == -1)) {
    auto msg = fmt::format("::getsockopt({}) failed: errno {}", socket_->fd(), errno);
    XLOGF(ERR, msg);
    return makeError(RPCCode::kSocketError, std::move(msg));
  }
  credentials_ = credentials;
  return Void{};
}

template <uint32_t CheckAndRemove, uint32_t WantToRemove, MethodName Name>
Transport::Action Transport::tryToSuspend() {
  auto flags = flags_.load(std::memory_order_acquire);
  while (true) {
    if (UNLIKELY(flags & kInvalidatedFlag)) {
      return Action::Fail;
    } else if ((flags & CheckAndRemove)) {
      flags_ &= ~CheckAndRemove;
      static monitor::CountRecorder recorder(fmt::format("common_{}_retry", Name.str()));
      recorder.addSample(1);
      return Action::Retry;
    }
    auto newFlags = flags & ~WantToRemove;
    if (LIKELY(flags_.compare_exchange_strong(flags, newFlags))) {
      // wait next epoll.
      static monitor::CountRecorder recorder(fmt::format("common_{}_suspend", Name.str()));
      recorder.addSample(1);
      return Action::Suspend;
    }
  }
}

void Transport::doRead(bool error, bool logError /* = true */) {
  lastUsedTime_.store(RelativeTime::now(), std::memory_order_release);

  auto guard = folly::makeGuard([startTime = std::chrono::steady_clock::now()] {
    auto elapsed = std::chrono::steady_clock::now() - startTime;
    readCPUTime.addSample(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
  });

  if (UNLIKELY(error)) {
    XLOGF_IF(WARNING, logError, "transport {} read error notified by epoll", describe());
    return tryToCleanUp(false);
  }

  flags_ &= ~kReadNewWakedFlag;
  while (true) {
    if (UNLIKELY(protocolType_ == ProtocolType::kHTTP)) {
      // Also parse retained pipeline bytes before recv: edge-triggered epoll
      // need not notify us again for data already consumed from the socket.
      auto parseResult = httpParser_->feed(readBuff_->data(), readBuff_->length());
      readBuff_->clear();
      if (parseResult == http::ParseResult::kError) {
        XLOGF_EVERY_MS(WARNING, 1000, "transport {} HTTP parse error: {}", describe(), httpParser_->errorReason());
        return tryToCleanUp(false);
      }
      if (parseResult == http::ParseResult::kComplete) {
        auto request = httpParser_->request();
        httpParser_->reset();

        // Keep the read slot until this response drains. This gives each HTTP
        // connection one in-flight request, preserves response order and applies
        // socket backpressure without an unbounded pending-request queue.
        auto flags = flags_.fetch_or(kHttpReadPaused);
        if (flags & kInvalidatedFlag) {
          resumeHttpRead();
          return;
        }
        // Tail handoff: the response may finish synchronously and resume reading,
        // so do not access the parser or read buffer after dispatching.
        ioWorker_.processHttpMsg(std::move(request), shared_from_this());
        return;
      }
    }

    auto result = socket_->recv(folly::MutableByteRange{readBuff_->writableTail(), readBuff_->tailroom()});
    if (UNLIKELY(result.hasError())) {
      XLOGF(WARNING, "transport {} receive failed: {}", describe(), result.error());
      return tryToCleanUp(false);
    }

    auto readSize = result.value();
    if (readSize == 0) {
      auto action = tryToSuspend<kReadNewWakedFlag, kReadAvailableFlag, "read_available">();
      if (action == Action::Suspend) {
        return;
      } else if (action == Action::Retry) {
        continue;
      } else if (action == Action::Fail) {
        XLOGF(WARNING, "transport {} ready to delete in read", describe());
        return tryToCleanUp(false);
      }
    }

    readBytes.addSample(readSize);
    batchReadSize.addSample(readSize);
    readBuff_->append(readSize);

    // Detect protocol on first data received.
    if (UNLIKELY(protocolType_ == ProtocolType::kUnknown) && readBuff_->length() > 0) {
      uint8_t firstByte = *readBuff_->data();
      if (firstByte >= 0x80) {
        protocolType_ = ProtocolType::kBinary;
      } else {
        protocolType_ = ProtocolType::kHTTP;
        httpParser_ = std::make_unique<http::HttpParser>();
        XLOGF(DBG, "transport {} detected HTTP protocol", describe());
      }
    }

    // The next iteration feeds only these newly received HTTP bytes.
    if (UNLIKELY(protocolType_ == ProtocolType::kHTTP)) {
      continue;
    }

    // Binary serde path (original logic).
    MessageWrapper msgWrapper(std::move(readBuff_));
    while (msgWrapper.headerComplete()) {
      // check message size.
      auto size = msgWrapper.header().size;
      if (UNLIKELY(size >= kMessageMaxSize)) {
        XLOGF(ERR, "transport {} receive a message with too large size: {}", describe(), size);
        return tryToCleanUp(false);
      }
      if (msgWrapper.messageComplete()) {
        // read a full message.
        msgWrapper.next();
      } else {
        break;
      }
    }

    if (msgWrapper.hasMessages()) {
      // allocate a new read buffer with remaining incomplete message.
      readBuff_ = msgWrapper.createFromRemain(kMessageReadBufferSize);
      // seek to beginning of the buffer and process this batch of messages.
      msgWrapper.seekBegin();
      ioWorker_.processMsg(std::move(msgWrapper), shared_from_this());
    } else if (msgWrapper.headerComplete() && msgWrapper.messageLength() > msgWrapper.capacity()) {
      readBuff_ = msgWrapper.createFromRemain(kMessageReadBufferSize);
    } else {
      // message is not complete, and the tail spase is enough to store the remaining part.
      readBuff_ = msgWrapper.detach();
    }
  }
}

void Transport::doWrite(bool error, bool logError /* = true */) {
  auto guard = folly::makeGuard([startTime = std::chrono::steady_clock::now()] {
    auto elapsed = std::chrono::steady_clock::now() - startTime;
    doWriteCPUTime.addSample(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
  });

  if (UNLIKELY(error)) {
    XLOGF_IF(WARNING, logError, "transport {} write error notified by epoll", describe());
    return tryToCleanUp(true);
  }

  flags_ &= ~(kWriteNewMsgFlag | kWriteNewWakedFlag);
  while (true) {
    // 1. collect items to write.
    auto newList = mpscWriteList_.takeOut();
    if (newList.empty() && inWritingList_.empty()) {
      socket_->flush();
      auto flags = flags_.load(std::memory_order_acquire);
      if (flags & kHttpResponsePending) {
        if (flags & kInvalidatedFlag) {
          return tryToCleanUp(true);
        }
        if (flags & kWriteNewMsgFlag) {
          // A response may have been published after takeOut(). Collect it
          // before treating the empty local write list as a completed response.
          flags_ &= ~kWriteNewMsgFlag;
          continue;
        }
        auto newFlags = flags & ~(kWriteHasMsgFlag | kHttpResponsePending | kHttpCloseAfterWrite);
        if (!flags_.compare_exchange_strong(flags, newFlags)) {
          continue;
        }
        // Release the write slot before resuming: inline I/O can immediately
        // process another request and start its response on this same thread.
        if (flags & kHttpCloseAfterWrite) {
          invalidate(false);
        } else {
          resumeHttpRead();
        }
        return;
      }
      auto action = tryToSuspend<kWriteNewMsgFlag, kWriteHasMsgFlag, "write_has_msg">();
      if (action == Action::Suspend) {
        return;
      } else if (action == Action::Retry) {
        continue;
      } else if (action == Action::Fail) {
        XLOGF(WARNING, "transport {} ready to delete in write", describe());
        return tryToCleanUp(true);
      }
    }

    // 2. concat write item list.
    if (!newList.empty()) {
      inWritingList_.concat(std::move(newList));
    }

    // 3. write remain data.
    if (!inWritingList_.empty()) {
      auto action = writeAll();
      if (action == Action::Suspend) {
        return;
      } else if (action == Action::Fail) {
        XLOGF(WARNING, "transport {} ready to delete in write", describe());
        return tryToCleanUp(true);
      }
    }
  }
}

Transport::Action Transport::writeAll() {
  auto guard = folly::makeGuard([startTime = std::chrono::steady_clock::now()] {
    auto elapsed = std::chrono::steady_clock::now() - startTime;
    writeAllCPUTime.addSample(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
  });

  constexpr uint32_t kMaxBatchSize = 64;
  struct iovec iov[kMaxBatchSize];

  while (!inWritingList_.empty()) {
    size_t expectedWriteSize = 0;
    uint32_t len = inWritingList_.toIOVec(iov, kMaxBatchSize, expectedWriteSize);
    hasSentMessage_.store(true, std::memory_order_release);
    auto result = socket_->send(iov, len);
    if (result.hasError()) {
      return Action::Fail;
    }

    writeBytes.addSample(result.value());
    batchWriteSize.addSample(result.value());
    inWritingList_.advance(result.value());
    if (result.value() < expectedWriteSize) {
      return tryToSuspend<kWriteNewWakedFlag, kWriteAvailableFlag, "write_available">();
    }
  }
  return Action::OK;
}

void Transport::tryToCleanUp(bool isWrite) {
  // try to start both read and write task with error flag.
  invalidate();

  // Candidate setup already handles path selection and attribution for its failures.
  if (closeReason_.load(std::memory_order_acquire) == CloseReason::kError) {
    ioWorker_.markTransportPathFailure(*this);
  }

  if (isWrite) {
    // clean up write status.
    auto retryList = inWritingList_.extractForRetry();
    retryList.concat(mpscWriteList_.takeOut().extractForRetry());
    if (!retryList.empty()) {
      ioWorker_.retryAsync(endpoint_, std::move(retryList));
    }
    wakeUpAfterLastReadAndWriteFinished(flags_ |= kLastWriteFinished);
  } else {
    wakeUpAfterLastReadAndWriteFinished(flags_ |= kLastReadFinished);
  }
}

void Transport::handleEvents(uint32_t epollEvents) {
  // 1. poll socket.
  auto results = socket_->poll(epollEvents);
  bool error = results.hasError();

  // 2. construct mask from events of poll.
  Socket::Events events = error ? (Socket::kEventReadableFlag | Socket::kEventWritableFlag) : results.value();
  bool doRead = events & Socket::kEventReadableFlag;
  bool doWrite = events & Socket::kEventWritableFlag;
  if (rdmaReadiness_) {
    if (error) {
      // Record a provisional CQ error before any asynchronous cleanup. If it
      // follows a readiness signal, publication may be racing with this poll.
      auto expected = CloseReason::kDeferred;
      closeReason_.compare_exchange_strong(expected, CloseReason::kUnpublishedError, std::memory_order_acq_rel);
      rdmaReadiness_->signal(results.error().code());
    } else if (doWrite && !rdmaReadiness_->signaled.load(std::memory_order_relaxed) && ibSocket()->ready()) {
      rdmaReadiness_->signal(StatusCode::kOK);
    }
  }
  uint32_t mask = 0;
  if (doRead) {
    mask |= (kReadAvailableFlag | kReadNewWakedFlag);
  }
  if (doWrite) {
    mask |= (kWriteAvailableFlag | kWriteNewWakedFlag);
  }

  // 3. start read/write tasks based on flags.
  auto flags = flags_.fetch_or(mask);
  if (UNLIKELY(flags & kInvalidatedFlag)) {
    // broken connection. do nothing.
    return;
  }
  if (error && (flags & kHttpReadPaused)) {
    // The paused read slot prevents epoll from starting a reader. A socket
    // error must still release that slot and discard the pending response.
    invalidate();
    // fetch_or(mask) above already claimed a suspended writer's available bit.
    // invalidate() therefore sees it as active; finish that claimed task here.
    if ((flags & kWriteAvailableFlag) == 0 && (flags & kWriteHasMsgFlag) != 0) {
      ioWorker_.startWriteTask(this, true);
    }
    return;
  }
  if (doRead && LIKELY((flags & kReadAvailableFlag) == 0)) {
    ioWorker_.startReadTask(this, error);
  }
  if (doWrite && LIKELY((flags & (kWriteAvailableFlag)) == 0 && (flags & kWriteHasMsgFlag) != 0)) {
    ioWorker_.startWriteTask(this, error);
  }
}

void Transport::wakeUpAfterLastReadAndWriteFinished(uint32_t flags) {
  constexpr auto kAllFinished = (kLastReadFinished | kLastWriteFinished);
  if ((flags & kAllFinished) == kAllFinished) {
    Waiter::instance().clearPendingRequestsOnTransportFailure(this);
    lastReadAndWriteFinished_.post();
  }
}

}  // namespace hf3fs::net
