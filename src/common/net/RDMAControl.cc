#include "common/net/RDMAControl.h"

#include <shared_mutex>

#include "common/monitor/Recorder.h"
#include "common/net/NodeSharedConcurrency.h"
#include "common/net/NodeSharedRDMABandwidth.h"
#include "common/net/Waiter.h"
#include "common/net/ib/IBSocket.h"
#include "common/serde/ClientContext.h"
#include "common/utils/BoostFileSystemWrappers.h"
#include "common/utils/Duration.h"

namespace hf3fs::net {
namespace {

monitor::ValueRecorder currentRDMATransmission{"common.rdma_control.current", std::nullopt, false};
monitor::LatencyRecorder transmissionPrepareLatency{"common.transmission.prepare_latency"};
monitor::LatencyRecorder transmissionWaitLatency{"common.transmission.wait_latency"};
monitor::LatencyRecorder transmissionNetworkLatency{"common.transmission.network_latency"};

}  // namespace

// The local map translates the negotiated verbs port to its host-wide bucket. Its lock only
// protects attachment and local config updates; cross-process reservations use the mapped bucket.
struct RDMATransmissionLimiter::NodeState {
  struct Port {
    enum class Membership { Dormant, Following, Configured };

    IBDevice::Ptr device;
    std::unique_ptr<NodeSharedRDMABandwidth> bucket;
    double ratio{};
    double burst{};
    Membership membership = Membership::Dormant;
    Status policyStatus = Status::OK;

    Result<Void> configure(uint8_t number, bool participate, double requestedRatio, double requestedBurst) {
      if (participate && membership == Membership::Configured) {
        if (policyStatus && ratio == requestedRatio && burst == requestedBurst) return Void{};
        RETURN_ON_ERROR(bucket->updatePolicy(ratio, burst, requestedRatio, requestedBurst));
      } else if (participate || membership != Membership::Dormant) {
        // A follower retries the join until the published policy matches its own.
        // It holds a membership lock but cannot use its unaccepted policy as the base for an update.
        auto matched = bucket->setParticipating(participate, requestedRatio, requestedBurst);
        RETURN_ON_ERROR(matched);
        if (!participate) {
          membership = Membership::Dormant;
        } else if (*matched) {
          membership = Membership::Configured;
        } else {
          if (membership != Membership::Following || ratio != requestedRatio || burst != requestedBurst) {
            XLOGF(ERR,
                  "shared RDMA bandwidth policy mismatch for {}:{} (requested ratio {}, burst {}), using published "
                  "policy",
                  device->name(),
                  number,
                  requestedRatio,
                  requestedBurst);
          }
          membership = Membership::Following;
        }
      }
      ratio = requestedRatio;
      burst = requestedBurst;
      return Void{};
    }
  };

  explicit NodeState(Path directory)
      : directory(std::move(directory)) {}

  Result<Void> attach(Port &port, uint8_t number, const RDMAControlConfig &config, bool participate) {
    auto lineRate = port.device->linkSpeedGbps(number) * 125'000'000ull;
    auto ratio = config.max_rdma_write_bandwidth_ratio();
    auto burst = config.max_rdma_write_bandwidth_burst_seconds();
    auto opened =
        NodeSharedRDMABandwidth::open(directory, port.device->name(), number, lineRate, ratio, burst, participate);
    RETURN_ON_ERROR(opened);
    port.bucket = std::move(*opened);
    port.ratio = ratio;
    port.burst = burst;
    port.membership = participate ? Port::Membership::Configured : Port::Membership::Dormant;
    return Void{};
  }

  Result<Void> initialize(const RDMAControlConfig &config, bool participate) {
    RETURN_ON_ERROR(boostFilesystemCreateDir(directory, true));
    auto sem = NodeSharedConcurrency::open(directory);
    RETURN_ON_ERROR(sem);
    decltype(ports) available;
    for (const auto &device : IBDevice::all()) {
      for (const auto &[number, attributes] : device->ports()) {
        auto &port = available[{device->id(), number}];
        port.device = device;
        // A port that is down at startup can attach after PORT_ACTIVE, before its first transfer.
        if (device->linkSpeedGbps(number)) {
          RETURN_ON_ERROR(attach(port, number, config, participate));
        }
      }
    }
    ports = std::move(available);
    concurrency = std::move(*sem);
    return Void{};
  }

  Result<Void> start(const RDMAControlConfig &config) {
    std::unique_lock lock(mutex);
    if (!startupResult) {
      bool participate = config.enable_node_shared();
      startupResult = initialize(config, participate);
      if (*startupResult) {
        enabled.store(participate, std::memory_order_release);
        ready = true;
      } else if (!participate) {
        XLOGF(WARN,
              "shared RDMA initialization in {} failed; this client will keep using local limits: {}",
              directory,
              startupResult->error());
        startupResult = Void{};
      }
    }
    return *startupResult;
  }

  void updatePolicy(const RDMAControlConfig &config) {
    std::unique_lock lock(mutex);
    if (!ready) return;
    bool participate = config.enable_node_shared();
    auto ratio = config.max_rdma_write_bandwidth_ratio();
    auto burst = config.max_rdma_write_bandwidth_burst_seconds();
    for (auto &[id, port] : ports) {
      if (!port.bucket) continue;
      auto result = port.configure(id.second, participate, ratio, burst);
      if (result) {
        port.policyStatus = Status::OK;
      } else {
        port.policyStatus = std::move(result.error());
        XLOGF(ERR,
              "updating shared RDMA bandwidth for {}:{} failed: {}",
              port.device->name(),
              id.second,
              port.policyStatus);
      }
    }
    enabled.store(participate, std::memory_order_release);
  }

  Result<std::optional<Duration>> reserve(uint8_t device,
                                          uint8_t number,
                                          uint64_t bytes,
                                          Duration maxWait,
                                          const RDMAControlConfig &config) {
    std::shared_lock lock(mutex);
    auto it = ports.find({device, number});
    if (it == ports.end()) {
      return makeError(RPCCode::kIBDeviceNotFound, fmt::format("unregistered shared RDMA port {}:{}", device, number));
    }
    auto &port = it->second;
    if (UNLIKELY(!port.bucket)) {
      lock.unlock();
      {
        std::unique_lock writeLock(mutex);
        if (!port.bucket) {
          Port connected;
          connected.device = port.device;
          RETURN_ON_ERROR(attach(connected, number, config, false));
          if (enabled.load(std::memory_order_relaxed)) {
            RETURN_ON_ERROR(connected.configure(number, true, connected.ratio, connected.burst));
          }
          port = std::move(connected);
        }
      }
      lock.lock();
    }
    // A failed first join has no membership lock. Holders can always reserve against the published policy.
    if (port.membership == Port::Membership::Dormant && !port.policyStatus) return makeError(port.policyStatus);
    return port.bucket->reserve(bytes, maxWait);
  }

  CoTryTask<Void> acquire(uint8_t deviceId,
                          uint8_t portNum,
                          uint64_t bytes,
                          std::optional<Duration> timeout,
                          const std::function<bool()> &pending,
                          const RDMAControlConfig &config) {
    // Legacy reverse apply carries no deadline. Only reserve a short distance ahead and
    // stop queueing once the original requester is gone (including advisory fallback).
    constexpr auto lookahead = 50_ms;
    auto start = RelativeTime::now();
    auto remaining = [&] { return timeout ? *timeout - (RelativeTime::now() - start) : lookahead; };
    auto cancellation = co_await folly::coro::co_current_cancellation_token;
    auto expired = [&] {
      return cancellation.isCancellationRequested() || remaining() <= Duration::zero() || (pending && !pending());
    };
    auto sleep = [](Duration delay) -> CoTask<bool> {
      if (delay <= Duration::zero()) co_return true;
      auto result = co_await folly::coro::co_awaitTry(folly::coro::sleep(delay));
      co_return !result.hasException();
    };
    while (bytes != 0 && !expired()) {
      auto reservation = reserve(deviceId, portNum, bytes, remaining(), config);
      CO_RETURN_ON_ERROR(reservation);
      if (*reservation) {
        if (!co_await sleep(**reservation)) co_return makeError(RPCCode::kRequestExpired);
        break;
      }
      if (timeout || !co_await sleep(1_ms)) {
        co_return makeError(RPCCode::kRequestExpired, "shared RDMA bandwidth admission timed out");
      }
    }
    // Peers predating the byte-count field still take a concurrency slot. The per-caller
    // threshold is re-read after each wait so a hot update also applies to queued work.
    auto backoff = 50_us;
    while (!expired()) {
      auto acquired = concurrency->tryAcquire(config.max_concurrent_transmission());
      CO_RETURN_ON_ERROR(acquired);
      if (*acquired) {
        if (remaining() > Duration::zero() && !cancellation.isCancellationRequested()) co_return Void{};
        auto released = concurrency->release();
        CO_RETURN_ON_ERROR(released);
        break;
      }
      if (!co_await sleep(std::min(backoff, remaining()))) break;
      backoff = std::min(backoff * 2, 1_ms);
    }
    co_return makeError(RPCCode::kRequestExpired, "shared RDMA admission expired");
  }

  Path directory;
  std::shared_mutex mutex;
  std::optional<Result<Void>> startupResult;
  std::atomic<bool> ready{false};
  std::atomic<bool> enabled{false};
  std::map<std::pair<uint8_t, uint8_t>, Port> ports;
  std::shared_ptr<NodeSharedConcurrency> concurrency;
};

RDMATransmissionLimiter::RDMATransmissionLimiter(const RDMAControlConfig &config)
    : config_(config),
      semaphore_(config.max_concurrent_transmission()),
      shared_(std::make_unique<NodeState>(config.node_shared_directory())) {
  std::vector<NicBandwidthLimiter::DeviceRate> nicRates;
  for (const auto &ibdev : IBDevice::all()) {
    nicRates.push_back({ibdev->id(), ibdev->linkSpeedGbps() * 125'000'000ull});
  }
  bandwidthLimiter_.init(nicRates);
}

RDMATransmissionLimiter::~RDMATransmissionLimiter() = default;

Result<Void> RDMATransmissionLimiter::start() { return shared_->start(config_); }

bool RDMATransmissionLimiter::nodeSharedReady() const { return shared_->ready; }

bool RDMATransmissionLimiter::nodeSharedEnabled() const { return shared_->enabled.load(std::memory_order_acquire); }

void RDMATransmissionLimiter::updateConfig() {
  auto limit = config_.max_concurrent_transmission();
  if (semaphore_.getUsableTokens() != std::min<size_t>(limit, semaphore_.getMaxTokens()))
    semaphore_.changeUsableTokens(limit);
  shared_->updatePolicy(config_);
}

CoTryTask<RDMATransmissionPermit> RDMATransmissionLimiter::acquire(RDMATransmissionLimiterPtr owner,
                                                                   bool nodeShared,
                                                                   uint8_t deviceId,
                                                                   uint8_t portNum,
                                                                   uint64_t bytes,
                                                                   std::optional<Duration> timeout,
                                                                   std::function<bool()> pending) {
  if (!owner) co_return makeError(StatusCode::kInvalidArg, "RDMA admission requires a shared limiter");
  if (nodeShared) {
    auto admitted = co_await shared_->acquire(deviceId, portNum, bytes, timeout, pending, config_);
    CO_RETURN_ON_ERROR(admitted);
  } else {
    auto ratio = config_.max_rdma_write_bandwidth_ratio();
    auto burst = config_.max_rdma_write_bandwidth_burst_seconds();
    if (timeout) {
      auto start = RelativeTime::now();
      if (!co_await bandwidthLimiter_.acquireFor(deviceId, bytes, ratio, burst, *timeout)) {
        co_return makeError(RPCCode::kRequestExpired, "RDMA bandwidth admission timed out");
      }
      auto remaining = std::max(Duration::zero(), *timeout - (RelativeTime::now() - start));
      if (!co_await semaphore_.co_try_wait_for(remaining)) {
        co_return makeError(RPCCode::kRequestExpired, "RDMA concurrency admission timed out");
      }
    } else {
      co_await bandwidthLimiter_.acquire(deviceId, bytes, ratio, burst);
      co_await semaphore_.co_wait();
    }
  }
  const auto current = current_.fetch_add(1, std::memory_order_relaxed) + 1;
  currentRDMATransmission.set(current);
  co_return RDMATransmissionPermit(std::move(owner), nodeShared);
}

void RDMATransmissionLimiter::signal(bool nodeShared, std::optional<Duration> latency) {
  const auto current = current_.fetch_sub(1, std::memory_order_relaxed) - 1;
  currentRDMATransmission.set(current);
  if (nodeShared) {
    auto result = shared_->concurrency->release();
    if (!result) XLOGF(CRITICAL, "release shared RDMA concurrency failed: {}", result.error());
  } else {
    semaphore_.signal();
  }
  if (latency) {
    transmissionNetworkLatency.addSample(*latency);
  }
}

CoTryTask<RDMATransmissionRsp> RDMAControlImpl::apply(serde::CallContext &ctx, const RDMATransmissionReq &req) {
  auto startTime = RelativeTime::now();
  auto *transport = ctx.transport().get();
  auto *ibSocket = transport ? transport->ibSocket() : nullptr;
  const bool nodeShared = limiter_->nodeSharedEnabled();
  std::function<bool()> pending;
  if (nodeShared) {
    pending = [uuid = req.uuid, transport] { return Waiter::instance().contains(uuid, transport); };
  }
  auto admitted = co_await limiter_->acquire(limiter_,
                                             nodeShared,
                                             ibSocket ? ibSocket->device()->id() : UINT8_MAX,
                                             ibSocket ? ibSocket->port().portNum() : 0,
                                             req.bytes,
                                             /*timeout=*/std::nullopt,
                                             std::move(pending));
  // An expired original request no longer owns a slot. The legacy reverse RPC still
  // acknowledges it, as it does if the waiter disappears after successful admission.
  if (!admitted && admitted.error().code() == RPCCode::kRequestExpired) co_return RDMATransmissionRsp{};
  CO_RETURN_ON_ERROR(admitted);
  transmissionWaitLatency.addSample(RelativeTime::now() - startTime);
  auto *expectedTransport = admitted->nodeShared() ? transport : nullptr;
  auto prepareLatency =
      Waiter::instance().setTransmissionPermit(req.uuid, std::move(*admitted), startTime, expectedTransport);
  if (UNLIKELY(!prepareLatency)) {
    admitted->release(0_ms);
  } else {
    transmissionPrepareLatency.addSample(*prepareLatency);
  }
  co_return RDMATransmissionRsp{};
}

CoTryTask<RDMAControlImpl::ReadGuard> RDMAControlImpl::acquireRead(uint8_t deviceId,
                                                                   uint8_t portNum,
                                                                   uint64_t bytes,
                                                                   Duration timeout) {
  if (timeout <= Duration::zero()) co_return makeError(RPCCode::kRequestExpired, "RDMA read admission expired");
  auto admitted = co_await limiter_->acquire(limiter_,
                                             limiter_->nodeSharedEnabled(),
                                             deviceId,
                                             portNum,
                                             bytes,
                                             timeout,
                                             /*pending=*/{});
  CO_RETURN_ON_ERROR(admitted);
  admitted->admittedAt_ = RelativeTime::now();
  co_return admitted;
}

}  // namespace hf3fs::net
