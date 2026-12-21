#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bits/types/struct_iovec.h>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/core.h>
#include <folly/CancellationToken.h>
#include <folly/Conv.h>
#include <folly/IPAddressV4.h>
#include <folly/IntrusiveList.h>
#include <folly/Likely.h>
#include <folly/MPMCQueue.h>
#include <folly/Memory.h>
#include <folly/Optional.h>
#include <folly/Range.h>
#include <folly/String.h>
#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/experimental/StampedPtr.h>
#include <folly/experimental/coro/AsyncGenerator.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Promise.h>
#include <folly/experimental/coro/SharedMutex.h>
#include <folly/experimental/coro/ViaIfAsync.h>
#include <folly/fibers/BatchSemaphore.h>
#include <folly/io/coro/Transport.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <folly/net/NetworkSocket.h>
#include <folly/small_vector.h>
#include <functional>
#include <gtest/gtest_prod.h>
#include <infiniband/verbs.h>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/monitor/Sample.h"
#include "common/net/EventLoop.h"
#include "common/net/Network.h"
#include "common/net/Socket.h"
#include "common/net/WriteItem.h"
#include "common/net/ib/CQNotificationWatchdog.h"
#include "common/net/ib/IBConnect.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Address.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/FdWrapper.h"
#include "common/utils/Result.h"
#include "common/utils/Shards.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"

namespace hf3fs {

namespace serde {
class ClientContext;
};

namespace net {
class IBConnectService;
class IBSocketManager;

namespace test {
class TestIBSocketPeerIP_PeerIPFromGID_Test;
class TestIBSocketPostTimeout;
class TestIBSocketCompletionFailure;
class TestIBSocketPartialPost;
class TestIBSocketSendReady;
}  // namespace test

struct IBSocketRuntime {
  struct CachedQueryRsp {
    IBQueryRsp rsp;
    SteadyTime cachedAt;
  };
  using QueryCacheMap = std::unordered_map<AddressList, CachedQueryRsp>;
  using SelectorBaseMap = std::unordered_map<AddressList, uint64_t>;
  using SlotNicMap = std::unordered_map<uint64_t, uint64_t>;

  // Stable per-endpoint random base used to spread the slot -> NIC-pair mapping
  // across clients (no longer incremented per connect; the mapping is rotated by
  // path suppression instead).
  Shards<SelectorBaseMap, 31> selectorBase;
  Shards<QueryCacheMap, 31> queryCache;

  uint64_t deviceSelectorBase(const AddressList &endpoint);

  static uint64_t slotKey(const AddressList &endpoint, uint32_t slot) {
    return folly::hash::hash_combine(std::hash<AddressList>{}(endpoint.tcp()), endpoint.affinity.key(), slot);
  }
  void setSlotNic(const AddressList &endpoint, uint32_t slot, uint64_t nic) {
    auto key = slotKey(endpoint, slot);
    slotNics.withLock([&](SlotNicMap &map) { map[key] = nic; }, key);
  }
  uint64_t slotNic(const AddressList &endpoint, uint32_t slot) {
    auto key = slotKey(endpoint, slot);
    return slotNics.withLock(
        [&](SlotNicMap &map) {
          auto it = map.find(key);
          return it == map.end() ? uint64_t{0} : it->second;
        },
        key);
  }
  Shards<SlotNicMap, 31> slotNics;

  // ===== RDMA path health (remote-NIC failover) =====
  // A "path" is a remote NIC of a server, identified by (endpoint address group, nic id)
  // where nic id = rdmaNicId(remote dev name, remote port). The two parts are combined
  // into a single 64-bit key (hash collisions are negligible and benign here).

  using PathHealthMap = std::unordered_map<uint64_t, RelativeTime>;

  // Normalize address types so TCP negotiation addresses and RDMA endpoint
  // addresses identify the same group, independent of the address used to connect.
  static uint64_t pathKey(const AddressList &endpoint, uint64_t nic) {
    return folly::hash::hash_combine(std::hash<AddressList>{}(endpoint.tcp()), nic);
  }

  // Failure entries are only erased by markPathSuccess, so paths of departed servers
  // would accumulate forever. When a shard grows past this threshold, entries much
  // older than any realistic cooldown are dropped opportunistically on the next mark.
  static constexpr size_t kPathHealthGCThreshold = 256;
  static constexpr Duration kPathHealthGCMaxAge = 10_min;

  // Record a failure on this path. [thread-safe]
  void markPathFailure(const AddressList &endpoint, uint64_t nic) {
    if (endpoint.empty() || nic == 0) {
      return;
    }
    auto key = pathKey(endpoint, nic);
    auto now = RelativeTime::now();
    pathHealth.withLock(
        [&](PathHealthMap &map) {
          map[key] = now;
          if (UNLIKELY(map.size() > kPathHealthGCThreshold)) {
            for (auto it = map.begin(); it != map.end();) {
              it = (now - it->second >= kPathHealthGCMaxAge) ? map.erase(it) : std::next(it);
            }
          }
        },
        key);
    pathHealthVersion.fetch_add(1, std::memory_order_release);
  }

  // Reset the failure state of this path after a successful connect. [thread-safe]
  void markPathSuccess(const AddressList &endpoint, uint64_t nic) {
    auto key = pathKey(endpoint, nic);
    bool erased = pathHealth.withLock([&](PathHealthMap &map) { return map.erase(key) > 0; }, key);
    if (erased) {
      pathHealthVersion.fetch_add(1, std::memory_order_release);
    }
  }

  // A path is suppressed if it failed recently (within cooldown). [thread-safe]
  bool isPathSuppressed(const AddressList &endpoint, uint64_t nic, Duration cooldown) {
    auto key = pathKey(endpoint, nic);
    return pathHealth.withLock(
        [&](PathHealthMap &map) {
          auto it = map.find(key);
          return it != map.end() && RelativeTime::now() < it->second + cooldown;
        },
        key);
  }

  Shards<PathHealthMap, 31> pathHealth;
  // Bumped on every path health change; used by transports to cache the verdict.
  std::atomic<uint64_t> pathHealthVersion{0};
};

class IBSocket : public Socket, folly::MoveOnly {
 public:
  struct Config : public ConfigBase<Config> {
    // for recorder
    CONFIG_HOT_UPDATED_ITEM(record_bytes_per_peer, false);
    CONFIG_HOT_UPDATED_ITEM(record_latency_per_peer, false);
    // common.ib.rdma_{wait,read,write}_latency; byte counters are always recorded.
    // The returned per-batch wait/transfer latencies are measured either way.
    CONFIG_HOT_UPDATED_ITEM(record_rdma_latency, true);

    // Temporary per-pool override for new CQs. INHERIT uses the global IBDevice
    // strategy; hot-update back to INHERIT to clear an override. Existing CQs stay unchanged.
    CONFIG_HOT_UPDATED_ITEM(cq_vector_strategy, CQVectorStrategy::INHERIT);

    // connection param
    CONFIG_HOT_UPDATED_ITEM(pkey_index, std::optional<uint16_t>());
    CONFIG_HOT_UPDATED_ITEM(roce_pkey_index, std::optional<uint16_t>());  // RoCE pkey should be 0
    CONFIG_HOT_UPDATED_ITEM(sl, (uint8_t)0);
    CONFIG_HOT_UPDATED_ITEM(traffic_class, std::optional<uint8_t>());  // for RoCE
    // CONFIG_HOT_UPDATED_ITEM(gid_index, std::optional<uint8_t>());      // for RoCE

    CONFIG_HOT_UPDATED_ITEM(start_psn, (uint32_t)0);  // 0: client picks a random PSN per connection
    CONFIG_HOT_UPDATED_ITEM(min_rnr_timer, (uint8_t)1);
    CONFIG_HOT_UPDATED_ITEM(timeout, (uint8_t)14);  // ibv_qp_attr.timeout
    CONFIG_HOT_UPDATED_ITEM(retry_cnt, (uint8_t)7);
    CONFIG_HOT_UPDATED_ITEM(rnr_retry, (uint8_t)0);

    CONFIG_HOT_UPDATED_ITEM(max_sge, 16u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(max_rdma_wr, 128u, ConfigCheckers::checkPositive);  // max number of RDMA WRs in send queue
    CONFIG_HOT_UPDATED_ITEM(max_rdma_wr_per_post,
                            32u,
                            ConfigCheckers::checkPositive);  // max number of RDMA WRs per ibv_post_send
    CONFIG_HOT_UPDATED_ITEM(max_rd_atomic, 16u, ConfigCheckers::checkPositive);  // ibv_qp_attr.max_rd_atomic

    CONFIG_HOT_UPDATED_ITEM(buf_size, (16u * 1024), ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(send_buf_cnt, 32u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(buf_ack_batch, 8u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(buf_signal_batch, 8u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(event_ack_batch, 128u, ConfigCheckers::checkPositive);

    // Consecutive productive periodic polls without a CQ event before retiring the
    // connection. Zero disables recovery; one is rejected as insufficient evidence.
    CONFIG_HOT_UPDATED_ITEM(cq_notification_stall_polls, 3u, [](uint32_t value) { return value == 0 || value >= 2; });

    CONFIG_HOT_UPDATED_ITEM(drain_timeout, 5_s);
    CONFIG_HOT_UPDATED_ITEM(drop_connections, 0u);
    CONFIG_HOT_UPDATED_ITEM(query_cache_ttl, 30_s);
    // An RDMA path (remote NIC) is suppressed for this duration after a failure.
    // Suppressed paths are deprioritized when selecting devices for new connections
    // and when picking pooled connections; they are never excluded entirely.
    CONFIG_HOT_UPDATED_ITEM(path_failover_cooldown, 5_s);
    CONFIG_HOT_UPDATED_ITEM(ibconnect_max_queue_time, 3_s);

    CONFIG_HOT_UPDATED_ITEM(max_accepted_connections, (size_t)0);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_accepts, (size_t)64);

   public:
    IBConnectConfig toIBConnectConfig(bool roce) const;
  };

  using Ptr = std::unique_ptr<IBSocket>;

  IBSocket(const Config &config, IBPort port = {});
  IBSocket(const Config &config, IBPort port, std::shared_ptr<std::atomic<int64_t>> connectionCount);
  ~IBSocket() override;

  // Connect to the server behind ctx. `slot` is the connection-pool slot index of this
  // socket: it deterministically stripes connections to the same endpoint over
  // distinct remote NICs (see IBQueryRsp::selectDevice). An explicit endpoint keeps
  // that identity stable when ctx uses a different TCP negotiation address.
  // rdmaSetupStarted becomes true after a successful device query. A connect RPC
  // given less than minTimeoutForPathFailure cannot suppress the NIC on timeout;
  // zero preserves the ordinary path-failure policy.
  // history temporarily avoids failed RDMA handshake pairs. Across negotiation
  // aliases it can also track NICs whose connect RPCs timed out.
  CoTryTask<void> connect(serde::ClientContext &ctx,
                          Duration timeout,
                          IBSocketRuntime &runtime,
                          uint32_t slot = 0,
                          AddressList endpoint = {},
                          bool *rdmaSetupStarted = nullptr,
                          Duration minTimeoutForPathFailure = Duration::zero(),
                          RDMAConnectHistory *history = nullptr,
                          RDMAPathPreference preference = {},
                          bool trackConnectRPCTimeouts = true);

  // Query once on an acquired TCP connection for all candidate QPs in this attempt.
  static CoTryTask<IBQueryRsp> queryDevices(serde::ClientContext &ctx,
                                            SteadyTime deadline,
                                            IBSocketRuntime &runtime,
                                            const AddressList &endpoint,
                                            Duration cacheTtl);

  // Use an acquired TCP connection to negotiate the selected pair and post its
  // initial SEND. The caller waits for READY and updates shared path health.
  CoTryTask<void> connectSelected(serde::ClientContext &ctx,
                                  const IBQueryRsp::Match &match,
                                  SteadyTime deadline,
                                  bool *remoteConnectFailed = nullptr);

  // Fetch a fresh remote-device list and report whether `nic` is advertised as active.
  // The fresh response replaces the runtime query cache used by the next connect.
  static CoTryTask<bool> probeRemoteNic(serde::ClientContext &ctx,
                                        Duration timeout,
                                        IBSocketRuntime &runtime,
                                        uint64_t nic,
                                        AddressList endpoint = {});
  Result<Void> accept(folly::IPAddressV4 ip, const IBConnectReq &req, Duration acceptTimeout = 15_s);

  // Identity of the remote NIC this socket is connected to (rdmaNicId of the remote
  // dev name and port), or 0 if unknown (not connected yet).
  uint64_t remoteNicId() const { return remoteNicId_.load(std::memory_order_acquire); }
  uint64_t localNicId() const { return port_ ? rdmaNicId(port_.dev()->name(), port_.portNum()) : 0; }
  // Readable remote NIC name ("dev:port") for logging.
  std::string remoteNicName() const { return fmt::format("{}:{}", peerInfo_.dev_name, peerInfo_.port); }

  // Live state of the local port this socket uses (port_.attr() is a snapshot taken at
  // open time; this reads the device's continuously-updated attributes). Used to tell
  // local faults from remote ones when attributing a transport failure.
  bool localPortActive() const {
    const auto *dev = port_.dev();
    if (dev == nullptr) {
      return true;
    }
    auto it = dev->ports().find(port_.portNum());
    if (it == dev->ports().end()) {
      return true;
    }
    auto state = it->second.attr.rlock()->state;
    return state == IBV_PORT_ACTIVE || state == IBV_PORT_ACTIVE_DEFER;
  }

  std::string describe() override { return *describe_.rlock(); };
  std::string describe() const { return *describe_.rlock(); }

  // Peer IP taken from the TCP peer that initiated the connect request (control plane).
  folly::IPAddressV4 peerIP() override { return peerIP_; };

  // Peer IP extracted from the peer RoCE GID (data plane). Only valid when the link
  // layer is RoCE (Ethernet) and the GID encodes an IPv4 address as IPv4-mapped IPv6;
  // otherwise returns std::nullopt.
  std::optional<folly::IPAddressV4> peerIPFromGID() const override;

  int fd() const override { return channel_->fd; }

  Result<Events> poll(uint32_t events) override;

  Result<size_t> send(folly::ByteRange buf);
  Result<size_t> send(struct iovec *iov, uint32_t cnt) override;
  Result<Void> flush() override;
  Result<size_t> recv(folly::MutableByteRange buf) override;

  CoTask<void> close();

  // Publish the software ERROR state and transition the QP to ERROR, without the graceful
  // close handshake. Existing posts retain their buffers until polling consumes their
  // terminal completions. Returns the ibv_modify_qp result (zero when there is no QP).
  // Used by the timed-post sweep and by tests to simulate a remote crash.
  int forceQpError();

  bool cqNotificationStalled() const { return cqNotificationStalled_.load(std::memory_order_relaxed); }

  // Send a empty message to check the liveness of the socket.
  // - if socket is known to be broken, return corresponding error.
  // - else send check message and return immediately
  //   - if the message cannot be delivered, an error will be returned in future during poll.
  Result<Void> check() override;

  // A snapshot for opportunistic one-sided IO; normal posting still checks state.
  bool ready() const { return state_.load(std::memory_order_acquire) == State::READY; }

  // Socket should already turn from ACCEPTED state to READY or ERROR state
  bool checkConnectFinished() const;

  /** RDMA operations. */
  CoTryTask<void> rdmaRead(const RDMARemoteBuf &remoteBuf, RDMABuf &localBuf) {
    return rdmaRead(remoteBuf, std::span(&localBuf, 1));
  }
  CoTryTask<void> rdmaRead(const RDMARemoteBuf &remoteBuf, std::span<RDMABuf> localBufs) {
    return rdma(IBV_WR_RDMA_READ, remoteBuf, localBufs);
  }

  CoTryTask<void> rdmaWrite(const RDMARemoteBuf &remoteBuf, RDMABuf &localBuf) {
    return rdmaWrite(remoteBuf, std::span(&localBuf, 1));
  }
  CoTryTask<void> rdmaWrite(const RDMARemoteBuf &remoteBuf, std::span<RDMABuf> localBufs) {
    return rdma(IBV_WR_RDMA_WRITE, remoteBuf, localBufs);
  }

 private:
  struct RDMAReq {
    uint64_t raddr;
    uint32_t rkey;
    uint32_t localBufFirst;
    uint32_t localBufCnt;

    RDMAReq()
        : RDMAReq(0, 0, 0, 0) {}
    RDMAReq(uint64_t raddr, uint32_t rkey, uint32_t localBufFirst, uint32_t localBufCnt)
        : raddr(raddr),
          rkey(rkey),
          localBufFirst(localBufFirst),
          localBufCnt(localBufCnt) {}
  };

 public:
  class RDMAReqBatch {
   public:
    RDMAReqBatch()
        : RDMAReqBatch(nullptr, ibv_wr_opcode(-1)) {}
    RDMAReqBatch(IBSocket *socket, ibv_wr_opcode opcode)
        : socket_(socket),
          opcode_(opcode),
          reqs_(),
          localBufs_() {}

    Result<Void> add(const RDMARemoteBuf &remoteBuf, RDMABuf localBuf);
    Result<Void> add(RDMARemoteBuf remoteBuf, std::span<RDMABuf> localBufs);

    void reserve(size_t numReqs, size_t numLocalBufs) {
      reqs_.reserve(numReqs);
      localBufs_.reserve(numLocalBufs);
    }

    void clear() {
      reqs_.clear();
      localBufs_.clear();
      totalBytes_ = 0;
      waitLatency_ = std::chrono::nanoseconds(0);
      transferLatency_ = std::chrono::nanoseconds(0);
    }

    ibv_wr_opcode opcode() const { return opcode_; }
    // Total payload bytes added to this batch (sum of local buffer sizes).
    size_t totalBytes() const { return totalBytes_; }
    // If timeout is non-zero and the batch does not complete within it, IBSocketManager's
    // periodic sweep (~200ms resolution) attempts to force the QP to ERROR. Submitted
    // WRs are still awaited until their terminal completions are consumed, keeping
    // their buffers alive. Permanent device/CQ failures can therefore prevent completion;
    // a successful WC racing the timeout may still produce a successful result.
    CoTryTask<void> post(Duration timeout = Duration::zero()) {
      return socket_->rdmaBatch(opcode_,
                                {reqs_.data(), reqs_.size()},
                                {localBufs_.data(), localBufs_.size()},
                                waitLatency_,
                                transferLatency_,
                                timeout);
    }

    std::chrono::nanoseconds waitLatency() const { return waitLatency_; };
    std::chrono::nanoseconds transferLatency() const { return transferLatency_; };

   private:
    IBSocket *socket_;
    ibv_wr_opcode opcode_;
    // A single-buffer request, the most common shape, needs no heap storage.
    folly::small_vector<RDMAReq, 1> reqs_;
    folly::small_vector<RDMABuf, 1> localBufs_;
    size_t totalBytes_ = 0;
    std::chrono::nanoseconds waitLatency_;
    std::chrono::nanoseconds transferLatency_;
  };

  RDMAReqBatch rdmaReadBatch() { return RDMAReqBatch(this, IBV_WR_RDMA_READ); }
  RDMAReqBatch rdmaWriteBatch() { return RDMAReqBatch(this, IBV_WR_RDMA_WRITE); }

  const IBDevice *device() const { return port_.dev(); }
  const IBPort &port() const { return port_; }

 private:
  static constexpr size_t kRDMAPostBatch = 8;

  enum class State {
    INIT,
    CONNECTING,
    ACCEPTED,
    READY,
    CLOSE,
    ERROR,
  };

  struct RDMAPostCtx {
    folly::IntrusiveListHook timedHook;  // links this post into timedPosts_ while it has a deadline
    std::optional<std::reference_wrapper<folly::fibers::BatchSemaphore>> sem;
    std::optional<folly::fibers::BatchSemaphore::Waiter> waiter;

    ibv_wr_opcode opcode;
    std::span<const RDMAReq> reqs;
    std::span<RDMABuf> localBufs;
    size_t bytes = 0;

    folly::coro::Baton baton;
    ibv_wc_status status = IBV_WC_SUCCESS;
    // If set (non-epoch), IBSocketManager's periodic sweep forces the QP to ERROR when this
    // post is still in flight past the deadline. Registered in IBSocket::timedPosts_.
    SteadyTime deadline{};
    std::chrono::steady_clock::time_point postBegin;
    std::chrono::steady_clock::time_point postEnd;

    CoTask<void> waitSem() {
      if (waiter.has_value()) {
        co_await waiter->baton;
      }
    }

    bool setError(ibv_wc_status error) {
      if (status == IBV_WC_SUCCESS) {
        status = error;
        return true;
      }
      return false;
    }

    __attribute__((no_sanitize("thread"))) void finish() {
      postEnd = std::chrono::steady_clock::now();
      baton.post();
    }
  };

  enum class WRType : uint16_t { SEND, RECV, ACK, RDMA, RDMA_LAST, CLOSE, CHECK };

 public:  // note: public to formatter
  struct WRId : private folly::StampedPtr<void> {
    using Base = folly::StampedPtr<void>;

    static uint64_t send(uint32_t signalCount) { return WRId::pack(signalCount, WRType::SEND); }
    static uint64_t recv(uint32_t bufIndex) { return WRId::pack(bufIndex, WRType::RECV); }
    static uint64_t ack() { return WRId::pack(nullptr, WRType::ACK); }
    static uint64_t rdma(RDMAPostCtx *ptr, bool last) {
      return WRId::pack(ptr, last ? WRType::RDMA_LAST : WRType::RDMA);
    }
    static uint64_t close() { return WRId::pack(nullptr, WRType::CLOSE); }
    static uint64_t check() { return WRId::pack(nullptr, WRType::CHECK); }

    static uint64_t pack(uint32_t val, WRType type) { return Base::pack((void *)(uint64_t)val, (uint16_t)type); }
    static uint64_t pack(void *ptr, WRType type) { return Base::pack(ptr, (uint16_t)type); }

    WRId(uint64_t raw)
        : Base{raw} {}

    WRType type() const { return static_cast<WRType>(stamp()); }

    uint32_t sendSignalCount() const {
      assert(type() == WRType::SEND);
      return (uint32_t)(uint64_t)ptr();
    }
    uint32_t recvBufIndex() const {
      assert(type() == WRType::RECV);
      return (uint32_t)(uint64_t)ptr();
    }
    RDMAPostCtx *rdmaPostCtx() const {
      assert(type() == WRType::RDMA || type() == WRType::RDMA_LAST);
      return (RDMAPostCtx *)ptr();
    }

    std::string describe() const {
      switch (type()) {
        case WRType::SEND:
          return fmt::format("[WRType::SEND, signal {}]", sendSignalCount());
        case WRType::RECV:
          return fmt::format("[WRType::RECV, bufIndex {}]", recvBufIndex());
        case WRType::ACK:
          return fmt::format("[WRType::ACK]");
        case WRType::RDMA:
          return fmt::format("[WRType::RDMA, ctx {}]", ptr());
        case WRType::RDMA_LAST:
          return fmt::format("[WRTpe::RDMA_LAST, ctx {}]", ptr());
        case WRType::CLOSE:
          return fmt::format("[WRType::CLOSE]");
        case WRType::CHECK:
          return fmt::format("[WRType::CHECK]");
      }
      assert(false);
      return fmt::format("[INVALID 0x{:016x}]", raw);
    }

    bool operator==(const WRId &other) const { return raw == other.raw; }
  };

  class ImmData {
    static constexpr size_t kTypeOffset = 24;
    static constexpr uint32_t kValMax = (1 << kTypeOffset) - 1;
    static constexpr uint32_t kValMask = kValMax;
    uint32_t val;

   public:
    enum class Type : uint8_t {
      ACK,
      CLOSE,
    };

    ImmData(__be32 val = 0)
        : val(folly::Endian::big32(val)) {}

    static ImmData ack(uint32_t count) { return create(Type::ACK, count); }
    static ImmData close() { return create(Type::CLOSE, 0); }
    static ImmData create(Type type, uint32_t val) {
      assert(type == Type::ACK || type == Type::CLOSE);
      assert(val <= kValMax);
      return folly::Endian::big32(((uint8_t)type << kTypeOffset) | val);
    }

    Type type() const { return Type(val >> kTypeOffset); }
    uint32_t data() const { return val & kValMask; }

    std::string describe() const {
      switch (type()) {
        case Type::ACK:
          return fmt::format("[ACK, count {}]", data());
        case Type::CLOSE:
          return fmt::format("[CLOSE]");
        default:
          return fmt::format("[INVALID 0x{:08x}]", val);
      }
    }

    operator __be32() const { return folly::Endian::big(val); }
  };
  static_assert(sizeof(ImmData) == sizeof(__be32));

 private:
  struct BufferMem : folly::MoveOnly {
    const IBDevice *dev = nullptr;
    int64_t total = 0;
    uint8_t *ptr = nullptr;
    ibv_mr *mr = nullptr;

    static Result<BufferMem> create(const IBDevice *dev, size_t bufSize, size_t bufCnt, unsigned int flags);
    BufferMem() = default;
    BufferMem(BufferMem &&o)
        : dev(std::exchange(o.dev, nullptr)),
          total(std::exchange(o.total, 0)),
          ptr(std::exchange(o.ptr, nullptr)),
          mr(std::exchange(o.mr, nullptr)) {}
    ~BufferMem();
  };

  class Buffers {
   public:
    void init(uint8_t *ptr, ibv_mr *mr, size_t bufSize, size_t bufCnt) {
      ptr_ = ptr;
      mr_ = mr;
      bufSize_ = bufSize;
      bufCnt_ = bufCnt;
    }

    uint8_t *getBuf(size_t idx) { return ptr_ + idx * bufSize_; }
    ibv_mr *getMr() { return mr_; }
    size_t getBufCnt() const { return bufCnt_; }
    size_t getBufSize() const { return bufSize_; }

   protected:
    uint8_t *ptr_ = nullptr;
    ibv_mr *mr_ = nullptr;
    size_t bufSize_ = 0;
    size_t bufCnt_ = 0;
  };

  class SendBuffers : public Buffers {
   public:
    void init(uint8_t *ptr, ibv_mr *mr, size_t bufSize, size_t bufCnt);
    void push(size_t cnts);
    bool empty();
    std::pair<size_t, folly::MutableByteRange &> front();
    void pop();

   private:
    alignas(folly::hardware_destructive_interference_size) std::atomic<uint64_t> tailIdx_{0};
    alignas(folly::hardware_destructive_interference_size) std::atomic<uint64_t> frontIdx_{0};
    std::pair<size_t, folly::MutableByteRange> front_;
  };

  class RecvBuffers : public Buffers {
   public:
    void init(uint8_t *ptr, ibv_mr *mr, size_t bufSize, size_t bufCnt);
    void push(uint32_t idx, uint32_t len);
    bool empty();
    std::pair<size_t, folly::ByteRange &> front();
    bool pop();

   private:
    folly::MPMCQueue<std::pair<uint32_t, uint32_t>> queue_;
    std::optional<std::pair<size_t, folly::ByteRange>> front_;
  };

  friend class IBConnectService;
  friend class test::TestIBSocketPeerIP_PeerIPFromGID_Test;
  friend class test::TestIBSocketPostTimeout;
  friend class test::TestIBSocketCompletionFailure;
  friend class test::TestIBSocketPartialPost;
  friend class test::TestIBSocketSendReady;

  int checkConfig() const;
  Result<Void> checkPort() const;

  struct LegacyConnectHealth {
    IBSocketRuntime &runtime;
    const AddressList &endpoint;
    Duration minTimeoutForPathFailure;
    std::vector<uint64_t> *timedOutNics;
  };
  CoTryTask<void> connectSelectedImpl(serde::ClientContext &ctx,
                                      const IBQueryRsp::Match &match,
                                      Duration timeout,
                                      std::optional<SteadyTime> deadline,
                                      const char *&stage,
                                      const LegacyConnectHealth *legacy,
                                      bool *remoteConnectFailed);
  Result<IBConnectInfo> getConnectInfo() const;
  void setPeerInfo(folly::IPAddressV4 ip, const IBConnectInfo &info);

  // ibv_create_qp & ibv_modify_qp
  [[nodiscard]] int qpCreate();
  [[nodiscard]] int qpInit();
  [[nodiscard]] int qpReadyToRecv();
  [[nodiscard]] int qpReadyToSend();
  void qpError();

  // Whether send WRs may be posted to the QP: true once qpReadyToSend() has moved it to
  // RTS. READY implies this, but CONNECTING does not: it is published while the QP is
  // still in INIT and stays there for the whole connect RPC. Providers need not reject
  // an early post (mlx5 queues the WR and rings the doorbell), so a path that may run in
  // CONNECTING must consult this flag instead of relying on ibv_post_send failing.
  // Never cleared: a QP that later enters ERROR accepts posts and flushes them.
  bool qpSendReady() const { return qpSendReady_.load(std::memory_order_acquire); }

  Result<Void> checkState();

  struct CQOperations {
    int (*getEvent)(ibv_comp_channel *, ibv_cq **, void **) = ibv_get_cq_event;
    int (*poll)(ibv_cq *, int, ibv_wc *) = ibv_poll_cq;
    int (*requestNotify)(ibv_cq *, int) = ibv_req_notify_cq;
  };
  Result<Events> pollWith(const CQOperations &ops, uint32_t epollEvents = 0);
  int cqPoll(Events &events, int (*poll)(ibv_cq *, int, ibv_wc *), size_t &completions);
  int cqGetEvent(int (*getEvent)(ibv_comp_channel *, ibv_cq **, void **));
  int cqRequestNotify(int (*requestNotify)(ibv_cq *, int));
  void wcError(const ibv_wc &wc);
  int wcSuccess(const ibv_wc &wc, Events &events);
  int onSended(const ibv_wc &wc, Events &events);
  int onRecved(const ibv_wc &wc, Events &events);
  int onAckSended(const ibv_wc &wc, Events &events);
  int onRDMAFinished(const ibv_wc &wc, Events &events);
  int onImmData(ImmData imm, Events &events);

  using PostSend = decltype(&ibv_post_send);

  int initBufs();
  int postSend(uint32_t idx, size_t len, uint32_t flags = 0);
  int postRecv(uint32_t idx);
  // Posts the buffers as one chained work request list (one QP lock and doorbell).
  int postRecvBatch(const uint32_t *idx, size_t cnt);
  int postAck();

  friend class IBSocketManager;
  class Drainer : public EventLoop::EventHandler, public std::enable_shared_from_this<Drainer> {
   public:
    using Ptr = std::shared_ptr<Drainer>;
    using WeakPtr = std::weak_ptr<Drainer>;

    static Ptr create(IBSocket::Ptr socket, std::weak_ptr<IBSocketManager> manager);

    Drainer(IBSocket::Ptr socket, std::weak_ptr<IBSocketManager> manager);
    ~Drainer() override;

    std::string describe() const { return socket_->describe(); }

    int fd() const override { return socket_->fd(); }
    void handleEvents(uint32_t /* epollEvents */) override;

   private:
    IBSocket::Ptr socket_;
    std::weak_ptr<IBSocketManager> manager_;
  };
  // Post the CLOSE message. Returns false without posting when the QP cannot send yet
  // (see qpSendReady) or the socket is not in a state that allows a graceful close.
  bool closeGracefully(PostSend postSend = ibv_post_send);
  bool drain();

  CoTryTask<void> rdma(ibv_wr_opcode opcode, const RDMARemoteBuf &remoteBuf, std::span<RDMABuf> localBufs) {
    RDMAReqBatch batch(this, opcode);
    CO_RETURN_ON_ERROR(batch.add(remoteBuf, localBufs));
    co_return co_await batch.post();
  }

  CoTryTask<void> rdmaBatch(ibv_wr_opcode opcode,
                            const std::span<const RDMAReq> reqs,
                            const std::span<RDMABuf> localBufs,
                            std::chrono::nanoseconds &waitLatency,
                            std::chrono::nanoseconds &transferLatency,
                            Duration postTimeout = Duration::zero());
  CoTryTask<void> rdmaPost(RDMAPostCtx &ctx, PostSend postSend = ibv_post_send);
  int rdmaPostWR(RDMAPostCtx &ctx, bool &completionPending, PostSend postSend);

  // Deadline tracking of in-flight RDMA posts (see RDMAReqBatch::post timeout). Each timed
  // post registers itself here for the duration of rdmaPost; IBSocketManager's periodic
  // timerfd sweep calls checkTimedPosts and forces the QP to ERROR on expiration. This
  // avoids any per-post timer/coroutine on the hot path.
  void registerTimedPost(RDMAPostCtx *ctx);
  void unregisterTimedPost(RDMAPostCtx *ctx);
  void checkTimedPosts(SteadyTime now);

  const Config &config_;
  IBConnectConfig connectConfig_;

  IBPort port_;
  // declared before qp_/cq_/channel_ so buffers are deregistered and freed after the QP is destroyed
  std::optional<BufferMem> mem_;
  std::unique_ptr<ibv_comp_channel, IBDevice::Deleter> channel_;
  std::unique_ptr<ibv_cq, IBDevice::Deleter> cq_;
  std::unique_ptr<ibv_qp, IBDevice::Deleter> qp_;

  folly::IPAddressV4 peerIP_;  // IP of TCP socket to setup connection
  IBConnectInfo peerInfo_;
  std::atomic<uint64_t> remoteNicId_{0};  // set by setPeerInfo
  folly::Synchronized<std::string> describe_;

  monitor::TagSet tag_;
  monitor::TagSet peerTag_;

  SteadyTime acceptTimeout_;
  std::atomic<State> state_ = State::INIT;
  std::atomic<bool> qpSendReady_ = false;  // QP has reached RTS, see qpSendReady()
  std::atomic<bool> closed_ = false;
  std::atomic<bool> closeMsgSended_ = false;
  size_t unackedEvents_ = 0;
  bool cqEventErrorLogged_ = false;
  uint64_t cqEvents_ = 0;
  CQNotificationWatchdog cqNotificationWatchdog_;
  std::atomic<bool> cqNotificationStalled_ = false;
  bool cqRecoveryPending_ = false;  // Retry a failed QP transition on subsequent polls.

  // socket send
  SendBuffers sendBufs_;
  size_t sendNotSignaled_ = 0;
  size_t sendSignaled_ = 0;
  size_t sendAcked_ = 0;
  std::atomic<uint64_t> sendWaitBufBegin_ = 0;

  // socket recv
  RecvBuffers recvBufs_;
  // Recv buffers consumed since the last ACK; they are reposted in one batch right before the ACK.
  static constexpr uint32_t kMaxRecvPending = 32;
  uint32_t recvNotAcked_ = 0;
  uint32_t ackPendingReposted_ = 0;  // consumed, already reposted but not yet ACKed (buf_ack_batch > 32 only)
  std::array<uint32_t, kMaxRecvPending> recvPending_{};
  std::atomic<int32_t> ackBufAvailable_ = 0;

  // RDMA
  folly::fibers::BatchSemaphore rdmaSem_{0};

  // in-flight RDMA posts with a deadline, swept by IBSocketManager. The socket registers
  // itself in the manager on the first timed post and unregisters in the destructor;
  // per-post bookkeeping only touches this socket-local lock: an O(1) link or
  // unlink of the post's own hook, with no allocation.
  struct TimedPosts {
    folly::IntrusiveList<RDMAPostCtx, &RDMAPostCtx::timedHook> posts;
    bool socketRegistered = false;
    std::shared_ptr<IBSocketManager> manager;
  };
  folly::Synchronized<TimedPosts, std::mutex> timedPosts_;

  // connection count tracking (shared with IBConnectService)
  std::shared_ptr<std::atomic<int64_t>> connectionCount_;

  // check
  std::atomic<bool> checkMsgSended_ = false;

  // Independent QP registration used by local port-down handling.
  IBDevice::PortSocketRegistrationPtr portRegistration_;
};

class IBSocketManager : public EventLoop::EventHandler, public std::enable_shared_from_this<IBSocketManager> {
 public:
  static std::shared_ptr<IBSocketManager> create();

  IBSocketManager(int fd)
      : timer_(fd) {}

  void stopAndJoin();

  void close(IBSocket::Ptr socket);

  // Registry of sockets that have (or had) timed RDMA posts (see IBSocket::timedPosts_).
  // The periodic sweep in handleEvents force-errors QPs with expired in-flight posts.
  // A registered socket must unregister before destruction.
  void registerTimedPostSocket(IBSocket *socket) { timedPostSockets_.lock()->insert(socket); }
  void unregisterTimedPostSocket(IBSocket *socket) { timedPostSockets_.lock()->erase(socket); }

  int fd() const override { return timer_; }
  void handleEvents(uint32_t /* events */) override;

 private:
  friend class IBSocket::Drainer;
  void remove(IBSocket::Drainer::Ptr drainer) { drainers_.lock()->erase(drainer); }

  FdWrapper timer_;
  folly::Synchronized<std::set<IBSocket::Drainer::Ptr>, std::mutex> drainers_;
  folly::Synchronized<std::multimap<SteadyTime, IBSocket::Drainer::WeakPtr>, std::mutex> deadlines_;
  folly::Synchronized<std::set<IBSocket *>, std::mutex> timedPostSockets_;
};

}  // namespace net
}  // namespace hf3fs
