#include "common/net/IOWorker.h"

#include <folly/Executor.h>
#include <folly/experimental/coro/Sleep.h>
#include <memory>

#include "common/net/Transport.h"
#include "common/net/tcp/TcpSocket.h"
#include "common/utils/Address.h"

namespace hf3fs::net {

Result<Void> IOWorker::start(const std::string &name) {
  return eventLoopPool_.start(name + "EL", config_.rdma_poll_interval_getter());
}

void IOWorker::stopAndJoin() {
  auto flags = flags_.fetch_or(kStopFlag);
  while (flags > kStopFlag) {
    XLOGF(INFO, "Waiting for {} tasks to finish...", (flags >> 1));
    std::this_thread::sleep_for(100ms);
    flags = flags_.load(std::memory_order_acquire);
  }

  // Stop the connection manager: signal stop and wait for all async tasks.
  // connectLoop checks stopped_ before each attempt and uses short timeouts
  // when stopped, so this should complete relatively quickly.
  connMgr_.stopAndJoin();

  eventLoopPool_.stopAndJoin();
  dropConnections(true, true);
  connExectorShared_.store(std::shared_ptr<folly::Executor::KeepAlive<>>());
}

Result<TransportPtr> IOWorker::addTcpSocket(folly::NetworkSocket sock, bool isDomainSocket /* = false */) {
  auto tcp = std::make_unique<TcpSocket>(sock.toFd(), config_.log_debug_info());
  RETURN_AND_LOG_ON_ERROR(tcp->init(isDomainSocket));

  auto type = tcp->peerAddr().type;
  auto transport = Transport::create(std::move(tcp), *this, type);
  RETURN_AND_LOG_ON_ERROR(transport->getPeerCredentials());

  connMgr_.addIncome(transport);

  auto result = eventLoopPool_.add(transport, (EPOLLIN | EPOLLOUT | EPOLLET));
  if (UNLIKELY(!result)) {
    connMgr_.remove(transport);
    RETURN_AND_LOG_ON_ERROR(result);
  }

  return Result<TransportPtr>(std::move(transport));
}

Result<TransportPtr> IOWorker::addIBSocket(std::unique_ptr<IBSocket> sock) {
  auto transport = Transport::create(std::move(sock), *this, Address::RDMA);
  connMgr_.addIncome(transport);

  auto result = eventLoopPool_.add(transport, (EPOLLIN | EPOLLOUT | EPOLLET), true);
  if (UNLIKELY(!result)) {
    connMgr_.remove(transport);
    RETURN_AND_LOG_ON_ERROR(result);
  }

  return Result<TransportPtr>(std::move(transport));
}

void IOWorker::sendAsync(AddressList endpoint, WriteList list) {
  auto transport = connMgr_.getReady(endpoint, *this);
  if (!transport) {
    // No ready connection yet. Retry after a short delay.
    retryAsync(std::move(endpoint), std::move(list));
    return;
  }
  auto failList = transport->send(std::move(list));
  if (failList.has_value()) {
    connMgr_.remove(transport);
    if (!failList.value().empty()) {
      retryAsync(std::move(endpoint), std::move(failList.value()));
    }
  }
}

void IOWorker::retryAsync(AddressList endpoint, WriteList list) {
  if (endpoint.empty()) {
    return;
  }
  // Drop requests whose waiter is gone (already completed / timed out / failed).
  // This bounds the retry loop by the RPC timeout: without it, a list destined
  // to an unreachable address would circulate here every wait_to_retry_send
  // interval forever, leaking WriteItems and repeatedly triggering connects.
  auto alive = list.extractAliveRequests();
  if (alive.empty()) {
    return;
  }
  auto flags = flags_ += kCountInc;
  if (flags & kStopFlag) {
    flags_ -= kCountInc;
  } else {
    waitAndRetry(std::move(endpoint), std::move(alive)).scheduleOn(&connExecutor_).start();
  }
}

CoTryTask<TransportPtr> IOWorker::acquireTransport(AddressList addrs, Duration timeout) {
  return connMgr_.acquire(std::move(addrs), *this, timeout);
}

TransportPtr IOWorker::tryAcquireTransport(AddressList addrs) {
  if (addrs.empty()) return nullptr;
  auto transport = connMgr_.getReady(std::move(addrs), *this, /*respectCooldown=*/true);
  if (transport && transport->isRDMA() && !transport->ibSocket()->ready()) return nullptr;
  return transport;
}

void IOWorker::markTransportPathFailure(Transport &tr) {
  auto addr = tr.serverAddr();
  if (!addr.isRDMA() || addr.ipAndPort() == 0) {
    return;
  }
  auto *ibSocket = tr.ibSocket();
  if (ibSocket == nullptr) {
    return;
  }
  if (ibSocket->cqNotificationStalled()) {
    // A local notification failure does not establish that the remote NIC is unhealthy.
    connMgr_.repairPathInBackground(tr.endpoint(), *this);
    return;
  }
  auto nic = ibSocket->remoteNicId();
  if (nic == 0) {
    return;
  }
  if (!ibSocket->localPortActive()) {
    // The local port is down: don't blame the remote NIC. Reconnects already avoid
    // inactive local ports during device selection.
    XLOGF(WARNING, "skip marking RDMA path failure (local port down): addr {} local {}", addr, ibSocket->describe());
    return;
  }
  XLOGF(WARNING, "mark RDMA path failure: addr {} remote nic {}", addr, ibSocket->remoteNicName());
  ibsocketRuntime_.markPathFailure(tr.endpoint(), nic);
  // invalidate() removed the failed transport from the pool before cleanup got
  // here. Restore the now-empty slot even when another healthy path is available.
  connMgr_.repairPathInBackground(tr.endpoint(), *this);
}

bool IOWorker::transportPathSuspect(Transport &tr) {
  auto addr = tr.serverAddr();
  if (!addr.isRDMA() || addr.ipAndPort() == 0) {
    return false;
  }
  // Fast path: reuse the cached verdict while the path health table is unchanged.
  // A cached *suspect* verdict is always recomputed so the cooldown expiry is observed.
  auto version = ibsocketRuntime_.pathHealthVersion.load(std::memory_order_acquire);
  auto cooldown = config_.ibsocket().path_failover_cooldown();
  if (tr.pathVerdictVersion() == version && tr.pathVerdictCooldownNs() == cooldown.count() && !tr.pathSuspectCached()) {
    return false;
  }
  auto *ibSocket = tr.ibSocket();
  if (ibSocket == nullptr) {
    return false;
  }
  auto nic = ibSocket->remoteNicId();
  if (nic == 0) {
    return false;
  }
  auto suspect = ibsocketRuntime_.isPathSuppressed(tr.endpoint(), nic, cooldown);
  tr.setPathVerdict(version, cooldown, suspect);
  return suspect;
}

CoTryTask<void> IOWorker::waitAndRetry(AddressList endpoint, WriteList list) {
  auto flagsGuard = folly::makeGuard([this] { flags_ -= kCountInc; });
  co_await folly::coro::sleep(config_.wait_to_retry_send().asMs());
  sendAsync(std::move(endpoint), std::move(list));
  co_return Void{};
}

void IOWorker::startReadTask(Transport *transport, bool error, bool logError /* = true */) {
  if ((transport->isTCP() && config_.read_write_tcp_in_event_thread()) ||
      (transport->isRDMA() && config_.read_write_rdma_in_event_thread())) {
    transport->doRead(error, logError);
  } else {
    executor_.pickNextFree().add(
        [tr = transport->shared_from_this(), error, logError] { tr->doRead(error, logError); });
  }
}

void IOWorker::startWriteTask(Transport *transport, bool error, bool logError /* = true */) {
  if ((transport->isTCP() && config_.read_write_tcp_in_event_thread()) ||
      (transport->isRDMA() && config_.read_write_rdma_in_event_thread())) {
    transport->doWrite(error, logError);
  } else {
    executor_.pickNextFree().add(
        [tr = transport->shared_from_this(), error, logError] { tr->doWrite(error, logError); });
  }
}

}  // namespace hf3fs::net
