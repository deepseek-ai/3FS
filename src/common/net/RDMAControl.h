#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "common/net/ib/IBDevice.h"
#include "common/serde/CallContext.h"
#include "common/serde/Service.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/NicBandwidthLimiter.h"
#include "common/utils/Semaphore.h"

namespace hf3fs::net {

struct RDMATransmissionReq {
  SERDE_STRUCT_FIELD(uuid, size_t{});
  // Number of bytes the remote peer is about to RDMA-write to us. Used by the client-side
  // rate limiter. Defaults to 0 for backward compatibility with older peers (no rate
  // limiting applied in that case).
  SERDE_STRUCT_FIELD(bytes, size_t{});
};

struct RDMATransmissionRsp {
  SERDE_STRUCT_FIELD(dummy, Void{});
};

SERDE_SERVICE(RDMAControl, 10) {
  // Access control off (full bypass): apply() only paces RDMA transmissions, is part
  // of the connection plumbing, and must never block a peer that already holds an
  // established connection.
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(apply, 1, RDMATransmissionReq, RDMATransmissionRsp);
};

class RDMAControlConfig : public ConfigBase<RDMAControlConfig> {
  // Participants using the same host-local directory share inbound bandwidth per port and
  // apply their own concurrency threshold to the combined number of in-flight transfers.
  CONFIG_HOT_UPDATED_ITEM(enable_node_shared, false);
  CONFIG_ITEM(node_shared_directory, Path{"/dev/shm"}, [](const Path &path) { return path.is_absolute(); });
  CONFIG_HOT_UPDATED_ITEM(max_concurrent_transmission, 64u);
  // Cap aggregate inbound RDMA traffic (peer writes and locally initiated reads), expressed
  // as a fraction (0..1) of the local NIC's physical line rate. 0 disables the limit.
  // Peer writes require peers new enough to report transmission bytes; older peers
  // (bytes==0) are not bandwidth-limited.
  CONFIG_HOT_UPDATED_ITEM(max_rdma_write_bandwidth_ratio, 0.0);
  // Burst tolerance (seconds) for the inbound RDMA bandwidth limiter: bucket capacity =
  // (line_rate x ratio) x burst_seconds. Smaller values produce smoother traffic.
  CONFIG_HOT_UPDATED_ITEM(max_rdma_write_bandwidth_burst_seconds, 0.1);
};

class RDMATransmissionLimiter;
using RDMATransmissionLimiterPtr = std::shared_ptr<RDMATransmissionLimiter>;

// A transfer releases the same concurrency slot it acquired, even if sharing is toggled in flight.
class RDMATransmissionPermit {
 public:
  RDMATransmissionPermit() = default;
  ~RDMATransmissionPermit() { release(); }

  RDMATransmissionPermit(const RDMATransmissionPermit &) = delete;
  RDMATransmissionPermit &operator=(const RDMATransmissionPermit &) = delete;
  RDMATransmissionPermit(RDMATransmissionPermit &&) noexcept = default;
  RDMATransmissionPermit &operator=(RDMATransmissionPermit &&other) noexcept {
    if (this != &other) {
      release();
      limiter_ = std::move(other.limiter_);
      nodeShared_ = other.nodeShared_;
      admittedAt_ = other.admittedAt_;
    }
    return *this;
  }

  explicit operator bool() const { return bool(limiter_); }
  bool nodeShared() const { return nodeShared_; }
  void release();
  void release(Duration latency);

 private:
  friend class RDMATransmissionLimiter;
  friend class RDMAControlImpl;
  RDMATransmissionPermit(RDMATransmissionLimiterPtr limiter, bool nodeShared)
      : limiter_(std::move(limiter)),
        nodeShared_(nodeShared) {}

  RDMATransmissionLimiterPtr limiter_;
  bool nodeShared_ = false;
  // Stamped only by acquireRead() for RAII timing; left unset on apply(), where Waiter supplies latency.
  std::optional<RelativeTime> admittedAt_;
};

class RDMATransmissionLimiter : public std::enable_shared_from_this<RDMATransmissionLimiter> {
 public:
  explicit RDMATransmissionLimiter(const RDMAControlConfig &config);
  ~RDMATransmissionLimiter();

  Result<Void> start();
  bool nodeSharedReady() const;
  bool nodeSharedEnabled() const;
  void updateConfig();
  CoTryTask<RDMATransmissionPermit> acquire(uint8_t deviceId,
                                            uint8_t portNum,
                                            uint64_t bytes,
                                            std::optional<Duration> timeout,
                                            std::function<bool()> pending = {}) {
    return acquire(weak_from_this().lock(), nodeSharedEnabled(), deviceId, portNum, bytes, timeout, std::move(pending));
  }

 private:
  friend class RDMAControlImpl;
  friend class RDMATransmissionPermit;
  // Reuses the caller's shared_ptr to avoid weak_from_this().lock() CAS on the hot path.
  CoTryTask<RDMATransmissionPermit> acquire(RDMATransmissionLimiterPtr owner,
                                            bool nodeShared,
                                            uint8_t deviceId,
                                            uint8_t portNum,
                                            uint64_t bytes,
                                            std::optional<Duration> timeout,
                                            std::function<bool()> pending);
  void signal(bool nodeShared, std::optional<Duration> latency);

  struct NodeState;
  const RDMAControlConfig &config_;
  Semaphore semaphore_;
  std::atomic<uint32_t> current_{};
  NicBandwidthLimiter bandwidthLimiter_;
  std::unique_ptr<NodeState> shared_;
};

inline void RDMATransmissionPermit::release() {
  if (limiter_) {
    limiter_->signal(nodeShared_, admittedAt_ ? std::optional(RelativeTime::now() - *admittedAt_) : std::nullopt);
    limiter_.reset();
  }
}

inline void RDMATransmissionPermit::release(Duration latency) {
  if (limiter_) {
    limiter_->signal(nodeShared_, latency);
    limiter_.reset();
  }
}

class RDMAControlImpl : public serde::ServiceWrapper<RDMAControlImpl, RDMAControl> {
 public:
  using ReadGuard = RDMATransmissionPermit;
  using Config = RDMAControlConfig;
  explicit RDMAControlImpl(const Config &config)
      : limiter_(std::make_shared<RDMATransmissionLimiter>(config)),
        guard_(config.addCallbackGuard([this] { limiter_->updateConfig(); })) {}

  Result<Void> start() { return limiter_->start(); }
  bool nodeSharedReady() const { return limiter_->nodeSharedReady(); }

  CoTryTask<RDMATransmissionRsp> apply(serde::CallContext &, const RDMATransmissionReq &req);

  CoTryTask<ReadGuard> acquireRead(uint8_t deviceId, uint8_t portNum, uint64_t bytes, Duration timeout);

 private:
  RDMATransmissionLimiterPtr limiter_;
  std::unique_ptr<ConfigCallbackGuard> guard_;
};

}  // namespace hf3fs::net
