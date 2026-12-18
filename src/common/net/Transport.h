#pragma once

#include <folly/Executor.h>
#include <folly/IPAddressV4.h>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "common/net/EventLoop.h"
#include "common/net/MessageHeader.h"
#include "common/net/Socket.h"
#include "common/net/WriteItem.h"
#include "common/net/http/HttpParser.h"
#include "common/net/ib/IBSocket.h"
#include "common/net/tcp/TcpSocket.h"
#include "common/utils/Address.h"
#include "common/utils/Duration.h"
#include "common/utils/Size.h"

namespace hf3fs::net {

class IOWorker;

// A wrapper of the underlying socket with read/write states.
class Transport : public EventLoop::EventHandler, public hf3fs::enable_shared_from_this<Transport> {
 protected:
  // not allowed to construct transport directly. use create instead.
  explicit Transport(std::unique_ptr<Socket> socket,
                     IOWorker &io_worker,
                     Address serverAddr,
                     AddressList endpoint = {});

 public:
  ~Transport() override;

  // create a transport from a socket with ownership.
  static std::shared_ptr<Transport> create(std::unique_ptr<Socket> socket, IOWorker &io_worker, Address::Type addrType);
  static std::shared_ptr<Transport> create(Address addr, IOWorker &io_worker, AddressList endpoint = {});

  // connect. `slot` is the connection-pool slot index (stripes RDMA connections over
  // distinct remote NICs, see IBSocket::connect). rdmaSetupStarted reports whether
  // failure happened after device query. Multi-address negotiation excludes
  // shortened client budgets from remote-NIC failure attribution.
  // Optional connect-loop history steers later attempts around failed paths.
  // Prefill tracks failed handshakes while keeping its connect RPC retry policy.
  CoTryTask<void> connect(Address addr,
                          Duration timeout,
                          IBSocketRuntime &runtime,
                          uint32_t slot = 0,
                          bool *rdmaSetupStarted = nullptr,
                          RDMAConnectHistory *history = nullptr,
                          RDMAPathPreference preference = {},
                          bool trackConnectRPCTimeouts = true);

  // Prepare an outgoing candidate before it is added to the event loop. Its
  // owner interprets failures until the transport is published to the pool.
  void deferPathFailureAttribution();
  CoTryTask<void> waitForRDMAReady(Duration timeout);
  // Commit publication against a concurrent provisional error or close.
  [[nodiscard]] bool enablePathFailureAttribution();

  // return the address of the server.
  Address serverAddr() const { return serverAddr_; }

  // Canonical address group owning this outgoing connection; empty for incoming connections.
  const AddressList &endpoint() const { return endpoint_; }

  // return IP of peer.
  folly::IPAddressV4 peerIP() const { return socket_->peerIP(); }

  // return the data-plane peer IP extracted from the RoCE GID, if any (see Socket).
  std::optional<folly::IPAddressV4> peerIPFromGID() const { return socket_->peerIPFromGID(); }

  // Per-connection cache of the access-control decision, packed as
  // (AccessControlList::cacheKey() | AccessLevel): [63:16] snapshot version,
  // [15:8] AclIpMode, [7:0] AccessLevel. 0 = empty (a valid entry is never 0: the
  // snapshot version starts at 1). The peer IPs are fixed per connection, so the
  // decision only changes when the whitelist or ip_mode does — which changes the key
  // and invalidates the entry by mismatch. See Processor::peerAccessLevel.
  std::atomic<uint64_t> &aclCacheSlot() { return aclCacheSlot_; }

  // is TCP or RDMA connection.
  bool isTCP() const { return serverAddr_.isTCP(); }
  bool isRDMA() const { return serverAddr_.isRDMA(); }
  IBSocket *ibSocket() { return dynamic_cast<IBSocket *>(socket_.get()); }

  // return the address of the peer.
  std::string describe() const { return socket_->describe(); }

  // send a list asynchronously. return a list to be retried if send failed. [thread-safe]
  std::optional<WriteList> send(WriteList list);

  // Resume HTTP reads, or close the connection, after this response has been written.
  void sendHttpResponse(std::string response, bool keepAlive);

  // invalidate this transport. [thread-safe]
  void invalidate(bool logError = true);

  // is invalidated or not.
  bool invalidated() const;

  // close IB socket.
  CoTask<void> closeIB();

  // Test-only: monotonic counter of how many times closeIB() actually closed an
  // RDMA socket (i.e. the path that destroys the IB QP).  Used by tests to
  // detect a "timeout -> closeIB -> reconnect -> timeout -> ..." dead loop.
  static uint64_t closeIBInvocationCount() { return sCloseIBCount_.load(std::memory_order_relaxed); }
  static void resetCloseIBInvocationCount() { sCloseIBCount_.store(0, std::memory_order_relaxed); }

  // check socket.
  Result<Void> check() { return socket_->check(); }

  // get credentials for UNIX domain socket.
  Result<Void> getPeerCredentials();

  // return credentials for UNIX domain socket.
  auto &credentials() const { return credentials_; }

  // whether any message has ever been successfully sent on this transport.
  bool hasSentMessage() const { return hasSentMessage_.load(std::memory_order_acquire); }

  // Cached RDMA-path-suspect verdict, keyed by IBSocketRuntime::pathHealthVersion.
  // Maintained by IOWorker::transportPathSuspect; see there for the protocol.
  uint64_t pathVerdictVersion() const { return pathVerdictVersion_.load(std::memory_order_acquire); }
  int64_t pathVerdictCooldownNs() const { return pathVerdictCooldownNs_.load(std::memory_order_acquire); }
  bool pathSuspectCached() const { return pathSuspect_.load(std::memory_order_acquire); }
  void setPathVerdict(uint64_t version, Duration cooldown, bool suspect) {
    pathSuspect_.store(suspect, std::memory_order_release);
    pathVerdictCooldownNs_.store(cooldown.count(), std::memory_order_release);
    pathVerdictVersion_.store(version, std::memory_order_release);
  }

  // is expired or not.
  bool expired(Duration expiredTime) const {
    return expiredTime != Duration::zero() && RelativeTime::now() >= lastUsedTime_.load() + expiredTime;
  }

  // file descriptor monitored by epoll. [EventHandler]
  int fd() const final { return socket_->fd(); }

 protected:
  enum class Action { OK, Retry, Suspend, Fail };
  template <uint32_t CheckAndRemove, uint32_t WantToRemove, MethodName Name>
  Action tryToSuspend();

  // Protocol type for this connection (detected on first read).
  enum class ProtocolType : uint8_t { kUnknown = 0, kBinary, kHTTP };

  // there is and at most one read task is being executed.
  void doRead(bool error, bool logError = true);

  // there is and at most one write task is being executed.
  void doWrite(bool error, bool logError = true);
  Action writeAll();

  // try to clean up the state of the socket.
  void tryToCleanUp(bool isWrite);

  // handle the events notified by epoll. [EventHandler]
  void handleEvents(uint32_t epollEvents) final;

  // wake up when read/write/poll finished.
  void wakeUpAfterLastReadAndWriteFinished(uint32_t flags);

 private:
  friend class IOWorker;

  std::optional<WriteList> sendImpl(WriteList list, uint32_t extraFlags);
  // Atomically hand the paused read slot back to a read task, including on invalidation.
  void resumeHttpRead();

  // the inner socket, TCP or RDMA.
  std::unique_ptr<Socket> socket_;
  // the object that actually handles the io work.
  IOWorker &ioWorker_;
  // connection executor to do RDMA socket close.
  std::weak_ptr<folly::Executor::KeepAlive<>> connExector_;
  // address of the remote server.
  Address serverAddr_;
  // Stable pool identity, independent of the address selected for negotiation.
  const AddressList endpoint_;
  // packed access-control decision cache, see aclCacheSlot().
  std::atomic<uint64_t> aclCacheSlot_{0};

  // protect the read and write for RDMA connection.
  std::mutex mutex_;

  // the inner state that supports atomic changes.
  alignas(folly::hardware_destructive_interference_size) std::atomic<uint32_t> flags_{0};

  // last used time.
  std::atomic<RelativeTime> lastUsedTime_ = RelativeTime::now();

  // whether any message has ever been successfully sent on this transport.
  std::atomic<bool> hasSentMessage_{false};

  // cached RDMA-path-suspect verdict (see IOWorker::transportPathSuspect).
  std::atomic<uint64_t> pathVerdictVersion_{std::numeric_limits<uint64_t>::max()};
  std::atomic<int64_t> pathVerdictCooldownNs_{std::numeric_limits<int64_t>::min()};
  std::atomic<bool> pathSuspect_{false};

  // Latch the first failure or closure. Errors detected during candidate setup
  // belong to the connect attempt even if transport cleanup happens later.
  enum class CloseReason : uint8_t { kNone = 0, kDeferred, kError, kAdministrative, kUnpublishedError };
  std::atomic<CloseReason> closeReason_{CloseReason::kNone};
  struct RDMAReadiness;
  std::unique_ptr<RDMAReadiness> rdmaReadiness_;

  // Protocol type (detected on first read).
  ProtocolType protocolType_ = ProtocolType::kUnknown;

  // for read.
  IOBufPtr readBuff_ = MessageWrapper::allocate(kMessageReadBufferSize);

  // HTTP parser (created lazily, only for HTTP connections).
  std::unique_ptr<http::HttpParser> httpParser_;

  // for UNIX domain socket.
  std::optional<struct ucred> credentials_;

  // the linked list in writing.
  WriteListWithProgress inWritingList_;
  // the linked list to be written.
  MPSCWriteList mpscWriteList_;

  // post when last read and write are finished.
  folly::coro::Baton lastReadAndWriteFinished_;

  // Test-only counter, see closeIBInvocationCount().
  static inline std::atomic<uint64_t> sCloseIBCount_{0};
};
using TransportPtr = std::shared_ptr<Transport>;

}  // namespace hf3fs::net
