#pragma once

#include <folly/Executor.h>
#include <folly/Synchronized.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/net/NetworkSocket.h>
#include <memory>

#include "common/net/EventLoop.h"
#include "common/net/Network.h"
#include "common/net/Processor.h"
#include "common/net/Transport.h"
#include "common/net/TransportPool.h"
#include "common/net/WriteItem.h"
#include "common/net/http/HttpParser.h"
#include "common/net/ib/IBSocket.h"
#include "common/utils/ConcurrencyLimiter.h"
#include "common/utils/Duration.h"

namespace hf3fs::net {

class ConnectionProbeTestHelper;

// A worker that handles all I/O tasks.
class IOWorker {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(read_write_tcp_in_event_thread, false);
    CONFIG_HOT_UPDATED_ITEM(read_write_rdma_in_event_thread, false);
    CONFIG_HOT_UPDATED_ITEM(tcp_connect_timeout, 1_s);
    CONFIG_HOT_UPDATED_ITEM(rdma_connect_timeout, 5_s);
    CONFIG_HOT_UPDATED_ITEM(wait_to_retry_send, 100_ms);
    CONFIG_ITEM(num_event_loop, 1u);
    // Poll one of eight RDMA connection buckets per interval, even without notifications. Zero disables it.
    CONFIG_HOT_UPDATED_ITEM(rdma_poll_interval, 50_ms, [](Duration value) {
      return value == Duration::zero() || value >= 1_ms;
    });

    CONFIG_OBJ(ibsocket, IBSocket::Config);
    // Named "transport_pool" for backwards-compatible config file keys.
    CONFIG_OBJ(transport_pool, ConnectionManager::Config);
    // Kept for config file backwards compatibility (no longer used internally).
    CONFIG_OBJ(connect_concurrency_limiter, ConcurrencyLimiterConfig, [](auto &c) { c.set_max_concurrency(4); });

    CONFIG_HOT_UPDATED_ITEM(log_debug_info, false);
  };

  IOWorker(Processor &processor,
           CPUExecutorGroup &executor,
           folly::IOThreadPoolExecutor &connExecutor,
           const Config &config)
      : processor_(processor),
        executor_(executor),
        connExecutor_(connExecutor),
        config_(config),
        connExectorShared_(std::make_shared<folly::Executor::KeepAlive<>>(&connExecutor_)),
        connMgr_(config_.transport_pool(), config_.log_debug_info()),
        eventLoopPool_(config_.num_event_loop()),
        ibsocketConfigGuard_(config.ibsocket().addCallbackGuard([this] {
          auto newVal = config_.ibsocket().drop_connections();
          if (dropConnections_.exchange(newVal) != newVal) {
            XLOGF(INFO, "ioworker@{} drop all connections", fmt::ptr(this));
            dropConnections();
          }
        })) {}
  ~IOWorker() { stopAndJoin(); }

  // start and stop.
  Result<Void> start(const std::string &name);
  void stopAndJoin();

  // add TCP socket with ownership into this IO worker. [thread-safe]
  Result<TransportPtr> addTcpSocket(folly::NetworkSocket sock, bool isDomainSocket = false);

  // add IBSocket with ownership into this IO worker. [thread-safe]
  Result<TransportPtr> addIBSocket(std::unique_ptr<IBSocket> sock);

  // send a batch of items asynchronously to specified address group. [thread-safe]
  void sendAsync(AddressList endpoint, WriteList list);

  // retry a batch of items asynchronously, retaining its address group. [thread-safe]
  void retryAsync(AddressList endpoint, WriteList list);

  // Acquire a ready (connected) transport for the given endpoint. [coroutine, thread-safe]
  // The endpoint may expose multiple equivalent addresses (all pointing to the same
  // server); connection-level failover across them is handled by ConnectionManager.
  // This waits until a connection is established or the timeout expires.
  // RDMA handshake completion may still be pending; send() waits for writability.
  CoTryTask<TransportPtr> acquireTransport(AddressList addrs, Duration timeout);

  // Return a pooled transport immediately if ready. A pending RDMA handshake
  // returns null without closing the transport. With no connection, trigger one
  // shared background attempt, respecting failed-address cooldown. [thread-safe]
  TransportPtr tryAcquireTransport(AddressList addrs);

  // Record an address-level failure to guide multi-address failover. [thread-safe]
  void markAddressFailure(Address addr) { connMgr_.markAddressFailure(addr); }

  // Reset the failure state of an address. [thread-safe]
  void markAddressSuccess(Address addr) { connMgr_.markAddressSuccess(addr); }

  // Mark the RDMA path (remote NIC) of an outgoing transport as failed. [thread-safe]
  void markTransportPathFailure(Transport &tr);

  // Whether the RDMA path of this transport is currently suppressed (failed recently).
  // Always false for TCP transports. The verdict is cached on the transport and only
  // recomputed when the path health table changes (or while suspect, to observe the
  // cooldown expiry). [thread-safe]
  bool transportPathSuspect(Transport &tr);

  // Whether the address is currently suppressed by multi-address failover. [thread-safe]
  bool addressSuppressed(Address addr) { return connMgr_.addressSuppressed(addr); }

  // drop all connections.
  void dropConnections(bool dropAll = true, bool dropIncome = false) { connMgr_.dropConnections(dropAll, dropIncome); }

  // Drop all connections in groups containing this address.
  void dropConnections(Address addr) { connMgr_.dropConnections(addr); }

  // Drop or check an exact outgoing group without scanning address aliases.
  void dropConnections(const AddressList &endpoint) { connMgr_.dropConnections(endpoint); }
  void checkConnections(const AddressList &endpoint, Duration expiredTime) {
    connMgr_.checkConnections(endpoint, expiredTime);
  }

  // Check connections in groups containing this address, or incoming connections for an invalid address.
  void checkConnections(Address addr, Duration expiredTime) { return connMgr_.checkConnections(addr, expiredTime); }

  // Snapshot only outgoing transports without keeping them alive. [thread-safe]
  std::vector<ConnectionManager::OutcomeTransportRef> snapshotOutcomeTransports() {
    return connMgr_.snapshotOutcomeTransports();
  }

  // Revalidate a snapshot entry before using its exact transport. [thread-safe]
  TransportPtr acquireOutcomeTransport(const ConnectionManager::OutcomeTransportRef &ref) {
    return connMgr_.acquireOutcomeTransport(ref);
  }

 protected:
  friend class Transport;
  friend class ConnectionManager;

  // remove a transport.
  void remove(TransportPtr transport) { connMgr_.remove(std::move(transport)); }

  // wait and retry.
  CoTryTask<void> waitAndRetry(AddressList endpoint, WriteList list);

  // start a `Transport::doRead` task in current thread or thread pool.
  void startReadTask(Transport *transport, bool error, bool logError = true);
  // start a `Transport::doWrite` task in current thread or thread pool.
  void startWriteTask(Transport *transport, bool error, bool logError = true);

  // process a message received by transport.
  void processMsg(MessageWrapper wrapper, TransportPtr tr) { processor_.processMsg(std::move(wrapper), std::move(tr)); }

  // process an HTTP request received by transport.
  void processHttpMsg(http::HttpRequest request, TransportPtr tr) {
    processor_.processHttpMsg(std::move(request), std::move(tr));
  }

  std::weak_ptr<folly::Executor::KeepAlive<>> connExecutorWeak() { return connExectorShared_.load(); }

 private:
  friend class ConnectionProbeTestHelper;

  Processor &processor_;
  CPUExecutorGroup &executor_;
  folly::IOThreadPoolExecutor &connExecutor_;
  const Config &config_;
  std::atomic<uint32_t> dropConnections_{0};

  // export a weak keep alive to Transport
  folly::atomic_shared_ptr<folly::Executor::KeepAlive<>> connExectorShared_;

  // Connection manager: handles both pool and connection establishment.
  ConnectionManager connMgr_;
  // monitor I/O events for all transports.
  EventLoopPool eventLoopPool_;

  std::unique_ptr<ConfigCallbackGuard> ibsocketConfigGuard_;

 public:
  IBSocketRuntime &ibsocketRuntime() { return ibsocketRuntime_; }

 private:
  IBSocketRuntime ibsocketRuntime_;

  constexpr static size_t kStopFlag = 1;
  constexpr static size_t kCountInc = 2;
  std::atomic<size_t> flags_{0};
};

}  // namespace hf3fs::net
