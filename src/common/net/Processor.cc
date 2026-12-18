#include "common/net/Processor.h"

#include "common/monitor/Recorder.h"

namespace hf3fs::net {
namespace {

monitor::CountRecorder compressedCount{"common.rpc.compressed_count"};
monitor::CountRecorder compressedBytes{"common.rpc.compressed_bytes"};
monitor::CountRecorder decompressedBytes{"common.rpc.decompressed_bytes"};

// In-flight (admitted, not yet finished) request count. Non-reset: acts as a gauge.
monitor::CountRecorder processingCount{"common.rpc.processing", {}, false};

monitor::TagSet refusedTags(std::string_view reason) {
  monitor::TagSet tags;
  tags.addTag(monitor::TagKey::kInstance, String(reason));
  return tags;
}

constexpr std::string_view kRefuseReasonNames[] = {"stopped", "limit", "pool_full"};

monitor::CountRecorder &refusedCount(Processor::RefuseReason reason) {
  static monitor::CountRecorder recorders[3] = {
      {"common.rpc.refused", refusedTags("stopped")},
      {"common.rpc.refused", refusedTags("limit")},
      {"common.rpc.refused", refusedTags("pool_full")},
  };
  return recorders[static_cast<size_t>(reason)];
}

}  // namespace

struct Processor::PreparedJob {
  struct Processing {
    Processor &owner;
    DynamicCoroutinesPool *registeredPool = nullptr;
    ~Processing() {
      if (registeredPool) {
        owner.unregisterPreparedRequest(registeredPool);
      }
      owner.subProcessing();
    }
  } processing;  // Destroy last, after the request and the transport reference.

  Job rpc;
  DynamicCoroutinesPool &pool;
  RelativeTime receivedAt;
  std::optional<RelativeTime> deadline;
  std::optional<serde::CallContext::PreparedRequest> payload;

  PreparedJob(Processor &owner, Job rpc, DynamicCoroutinesPool &pool, RelativeTime receivedAt)
      : processing{owner},
        rpc(std::move(rpc)),
        pool(pool),
        receivedAt(receivedAt) {}
};

void Processor::addProcessingSample(int64_t delta) { processingCount.addSample(delta); }

void Processor::stopAndJoin() {
  flags_.fetch_or(kStopFlag);
  keyedAdmissionStopped_.store(true, std::memory_order_release);
  decltype(keyedPools_) pools;
  {
    std::lock_guard lock(keyedPoolsMutex_);
    pools.swap(keyedPools_);
  }
  // Close this processor's pending work before waiting. Another processor may
  // still be using any of the same pools.
  for (auto &[pool, admission] : pools) {
    admission.stop();
  }

  auto flags = flags_.load(std::memory_order_acquire);
  while (processingRequestsNum(flags) != 0) {
    XLOGF(INFO, "Waiting for {} requests to finish...", processingRequestsNum(flags));
    std::this_thread::sleep_for(100ms);
    flags = flags_.load(std::memory_order_acquire);
  }
}

bool Processor::registerPreparedRequest(PreparedJob &job) {
  std::lock_guard lock(keyedPoolsMutex_);
  if (keyedAdmissionStopped_.load(std::memory_order_acquire)) {
    return false;
  }
  auto [it, inserted] = keyedPools_.try_emplace(&job.pool);
  if (inserted) {
    it->second.stop = job.pool.makeKeyedOwnerStopper(keyedAdmissionStopped_);
  }
  ++it->second.outstanding;
  job.processing.registeredPool = &job.pool;
  return true;
}

void Processor::unregisterPreparedRequest(DynamicCoroutinesPool *pool) {
  std::lock_guard lock(keyedPoolsMutex_);
  if (auto it = keyedPools_.find(pool); it != keyedPools_.end() && --it->second.outstanding == 0) {
    keyedPools_.erase(it);
  }
}

bool Processor::authorizeSerdeCall(serde::CallContext &ctx, const serde::CallContext::ServiceWrapper &service) {
  // Services such as IBConnect that opt out of the whitelist keep the default admin level.
  if (!service.accessControl) {
    return true;
  }

  auto &tr = *ctx.transport();
  auto accessLevel = peerAccessLevel(tr);
  const auto &packet = ctx.packet();
  auto methodAccess = service.access != nullptr ? service.access(packet.methodId) : serde::MethodAccess::Read;
  if (accessLevel != AccessLevel::kDenied &&
      (methodAccess != serde::MethodAccess::Admin || accessLevel == AccessLevel::kAdmin) &&
      (methodAccess != serde::MethodAccess::Write || accessLevel != AccessLevel::kRO)) {
    ctx.setPeerAccessLevel(accessLevel);
    return true;
  }

  auto code = (accessLevel != AccessLevel::kDenied && methodAccess == serde::MethodAccess::Write)
                  ? StatusCode::kReadOnlyMode
                  : StatusCode::kAccessDenied;
  auto gidIP = tr.peerIPFromGID();
  auto peerDesc = fmt::format("{} (gid {})", tr.peerIP().str(), gidIP ? gidIP->str() : "n/a");
  static std::atomic<uint64_t> deniedCnt{0};
  if ((deniedCnt.fetch_add(1) & 0x3ff) == 0) {
    XLOGF(WARN,
          "Access control: peer {} denied method {}.{}, level {}",
          peerDesc,
          packet.serviceId,
          packet.methodId,
          (int)accessLevel);
  }
  ctx.onError(makeError(
      code,
      fmt::format("Access control: peer {} denied method {}.{}", peerDesc, packet.serviceId, packet.methodId)));
  return false;
}

void Processor::configureSerdeCall(serde::CallContext &ctx) {
  ctx.setRejectExpired(config_.reject_expired_requests());
  const auto &packet = ctx.packet();
  if (packet.useCompress()) {
    // A client that sets compressPayload() can decompress a payload-only response.
    ctx.responseOptions().compression = {config_.response_compression_level(),
                                         config_.response_compression_threshold(),
                                         packet.compressPayload()};
  }
}

CoTask<void> Processor::processSerdeRequest(IOBufPtr buf,
                                            serde::MessagePacket<> packet,
                                            TransportPtr tr,
                                            RelativeTime receivedAt) {
  auto guard = folly::makeGuard([&] { subProcessing(); });
  (void)buf;  // Keep packet.payload alive.
  auto &service = serdeServices_.getServiceById(packet.serviceId, tr->isRDMA());
  serde::CallContext ctx(packet, std::move(tr), service, receivedAt);
  if (authorizeSerdeCall(ctx, service)) {
    configureSerdeCall(ctx);
    co_await ctx.handle();
  }
}

void Processor::tryToProcessSerdeRequest(IOBufPtr buf,
                                         serde::MessagePacket<> &packet,
                                         TransportPtr tr,
                                         RelativeTime receivedAt,
                                         folly::Executor *currentExecutor,
                                         bool last) {
  auto *pool = coroutinesPoolGetter_ ? coroutinesPoolGetter_(packet) : nullptr;
  auto flags = addProcessing();
  auto guard = folly::makeGuard([&] { subProcessing(); });

  if (UNLIKELY(needRefuse(flags, /*bypassLimit=*/pool != nullptr))) {
    refuseSerdeRequest(packet, std::move(tr), flags, refuseReason(flags));
    return;
  }
  if (UNLIKELY(isFrozen(flags, tr->isRDMA()))) {
    return;
  }

  if (pool != nullptr) {
    if (pool->keyedQueueEnabled()) {
      const auto &service = serdeServices_.getServiceById(packet.serviceId, tr->isRDMA());
      if (auto prepare = service.getter(packet.methodId).prepare) {
        auto job = std::make_shared<PreparedJob>(*this, Job{std::move(buf), packet, std::move(tr)}, *pool, receivedAt);
        guard.dismiss();
        if (registerPreparedRequest(*job)) {
          dispatchRequestPreparation(std::move(job), prepare, currentExecutor != nullptr);
        } else {
          refuseKeyedRequest(*job, KeyedRefuseReason::kStopped);
        }
        return;
      }
    }
    if (pool->tryEnqueue(processSerdeRequest(std::move(buf), packet, tr, receivedAt))) {
      guard.dismiss();
    } else {
      refuseSerdeRequest(packet, std::move(tr), flags, RefuseReason::PoolFull);
    }
    return;
  }
  auto task = processSerdeRequest(std::move(buf), packet, std::move(tr), receivedAt);
  guard.dismiss();
  if (last && currentExecutor != nullptr) {
    // The caller's RequestContext is restored when the task suspends.
    std::move(task).scheduleOn(currentExecutor).startInlineUnsafe(kIgnoreResult);
  } else {
    std::move(task).scheduleOn(&executor_.pickNext()).start(kIgnoreResult);
  }
}

void Processor::dispatchRequestPreparation(std::shared_ptr<PreparedJob> job,
                                           serde::CallContext::RequestPreparer prepare,
                                           bool onProcessorThread) {
  if (onProcessorThread) {
    preparePooledRequest(std::move(job), prepare);
    return;
  }

  // With inline unpacking enabled this is an I/O thread. Bound the extra handoff
  // to the processor executor, where it is safe to decode the typed request.
  const auto limit = size_t(job->pool.queueCapacity()) + job->pool.capacity();
  if (keyedPreparationPending_.fetch_add(1, std::memory_order_relaxed) >= limit) {
    keyedPreparationPending_.fetch_sub(1, std::memory_order_relaxed);
    refuseKeyedRequest(*job, KeyedRefuseReason::kPreparationFull);
    return;
  }
  executor_.pickNext().add([this, job = std::move(job), prepare] {
    auto guard = folly::makeGuard([&] { keyedPreparationPending_.fetch_sub(1, std::memory_order_relaxed); });
    preparePooledRequest(job, prepare);
  });
}

void Processor::preparePooledRequest(std::shared_ptr<PreparedJob> job, serde::CallContext::RequestPreparer prepare) {
  auto &packet = job->rpc.packet;
  auto &tr = job->rpc.tr;
  if (tr->invalidated()) {
    return;
  }
  if (isStopped(flags_.load(std::memory_order_acquire))) {
    refuseKeyedRequest(*job, KeyedRefuseReason::kStopped);
    return;
  }
  auto &service = serdeServices_.getServiceById(packet.serviceId, tr->isRDMA());
  serde::CallContext ctx(packet, tr, service, job->receivedAt);
  if (!authorizeSerdeCall(ctx, service)) {
    return;
  }
  if (config_.reject_expired_requests() && ctx.isExpired()) {
    ctx.onExpired();
    return;
  }

  job->payload = prepare(ctx);
  if (!job->payload) {
    return;
  }
  if (keyedAdmissionStopped_.load(std::memory_order_acquire)) {
    refuseKeyedRequest(*job, KeyedRefuseReason::kStopped);
    return;
  }
  if (!job->payload->uid) {
    if (!job->pool.tryEnqueue(runPreparedRequest(job))) {
      refuseSerdeRequest(packet, tr, flags_.load(std::memory_order_acquire), RefuseReason::PoolFull);
    }
    return;
  }

  if (const auto &ts = packet.timestamp; config_.reject_expired_requests() && ts && ts->timeout > 0) {
    const auto maxTime = std::chrono::nanoseconds::max();
    if (ts->timeout <= std::chrono::duration_cast<std::chrono::microseconds>(maxTime).count()) {
      const auto timeout = Duration(std::chrono::microseconds(ts->timeout));
      if (job->receivedAt <= RelativeTime(maxTime) - timeout) {
        job->deadline = job->receivedAt + timeout;
      }
    }
  }

  using Discard = DynamicCoroutinesPool::KeyedDiscardReason;
  using Enqueue = DynamicCoroutinesPool::KeyedEnqueueResult;
  auto onDiscard = [this, job](Discard reason) {
    switch (reason) {
      case Discard::kExpired:
        refuseKeyedRequest(*job, KeyedRefuseReason::kRequestExpired);
        break;
      case Discard::kStopped:
        refuseKeyedRequest(*job, KeyedRefuseReason::kStopped);
        break;
      case Discard::kUidDisabled:
        refuseKeyedRequest(*job, KeyedRefuseReason::kUidDisabled);
        break;
      case Discard::kUidFull:
        refuseKeyedRequest(*job, KeyedRefuseReason::kUidFull);
        break;
    }
  };
  auto outcome = job->pool.tryEnqueueKeyed(runPreparedRequest(job),
                                           {.uid = *job->payload->uid,
                                            .deadline = job->deadline,
                                            .onDiscard = std::move(onDiscard),
                                            .ownerStopped = &keyedAdmissionStopped_});
  switch (outcome) {
    case Enqueue::kEnqueued:
      break;
    case Enqueue::kUidDisabled:
      refuseKeyedRequest(*job, KeyedRefuseReason::kUidDisabled);
      break;
    case Enqueue::kUidFull:
      refuseKeyedRequest(*job, KeyedRefuseReason::kUidFull);
      break;
    case Enqueue::kPoolFull:
      refuseKeyedRequest(*job, KeyedRefuseReason::kPoolFull);
      break;
    case Enqueue::kExpired:
      refuseKeyedRequest(*job, KeyedRefuseReason::kRequestExpired);
      break;
    case Enqueue::kStopped:
      refuseKeyedRequest(*job, KeyedRefuseReason::kStopped);
      break;
  }
}

CoTask<void> Processor::runPreparedRequest(std::shared_ptr<PreparedJob> job) {
  auto &rpc = job->rpc;
  if (rpc.tr->invalidated()) {
    co_return;
  }
  if (keyedAdmissionStopped_.load(std::memory_order_acquire)) {
    refuseKeyedRequest(*job, KeyedRefuseReason::kStopped);
    co_return;
  }
  if (job->deadline && RelativeTime::now() >= *job->deadline) {
    refuseKeyedRequest(*job, KeyedRefuseReason::kRequestExpired);
    co_return;
  }

  auto &service = serdeServices_.getServiceById(rpc.packet.serviceId, rpc.tr->isRDMA());
  serde::CallContext ctx(rpc.packet, rpc.tr, service, job->receivedAt);
  // ACLs can reload while a request is waiting for a worker.
  if (authorizeSerdeCall(ctx, service)) {
    configureSerdeCall(ctx);
    ctx.setPreparedRequest(*job->payload);
    co_await ctx.handle();
  }
}

void Processor::refuseKeyedRequest(PreparedJob &job, KeyedRefuseReason reason) {
  static constexpr std::string_view names[] =
      {"uid_full", "pool_full", "preparation_full", "request_expired", "stopped", "uid_disabled"};
  static constexpr std::string_view metric = "common.rpc.keyed_queue.refused";
  static monitor::CountRecorder recorders[] = {
      {metric, refusedTags(names[0])},
      {metric, refusedTags(names[1])},
      {metric, refusedTags(names[2])},
      {metric, refusedTags(names[3])},
      {metric, refusedTags(names[4])},
      {metric, refusedTags(names[5])},
  };
  auto reasonIndex = static_cast<size_t>(reason);
  recorders[reasonIndex].addSample(1);

  auto &rpc = job.rpc;
  if (rpc.tr->invalidated()) {
    return;
  }
  auto &service = serdeServices_.getServiceById(rpc.packet.serviceId, rpc.tr->isRDMA());
  serde::CallContext ctx(rpc.packet, rpc.tr, service, job.receivedAt);
  if (reason == KeyedRefuseReason::kRequestExpired) {
    ctx.onExpired();
  } else {
    const auto code = reason == KeyedRefuseReason::kUidDisabled ? StatusCode::kAccessDenied : RPCCode::kRequestRefused;
    ctx.onError(makeError(
        code,
        fmt::format("Refuse request {}:{}: {}", rpc.packet.serviceId, rpc.packet.methodId, names[reasonIndex])));
  }
}

void Processor::refuseSerdeRequest(serde::MessagePacket<> &packet, TransportPtr tr, size_t flags, RefuseReason reason) {
  refusedCount(reason).addSample(1);
  auto msg = fmt::format("Refuse request {}:{}, reason: {}, processing: {}",
                         packet.serviceId,
                         packet.methodId,
                         kRefuseReasonNames[static_cast<size_t>(reason)],
                         processingRequestsNum(flags));
  // Rate-limited: during an overload this fires for every incoming request
  // (hundreds of thousands per minute) and logging becomes a hot path.
  XLOGF_EVERY_MS(WARN, 1000, "{}", msg);
  auto &service = serdeServices_.getServiceById(packet.serviceId, tr->isRDMA());
  serde::CallContext ctx(packet, std::move(tr), service);
  ctx.onError(makeError(RPCCode::kRequestRefused, msg));
}

Result<Void> Processor::decompressSerdeMsg(IOBufPtr &buf, TransportPtr &tr) {
  auto length = buf->length();
  auto bound = ZSTD_decompressBound(buf->data(), length);
  if (UNLIKELY(ZSTD_isError(bound))) {
    XLOGF(ERR, "decompress get bound error: {}, peer: {}", ZSTD_getErrorName(bound), tr->describe());
    tr->invalidate();
    return makeError(RPCCode::kVerifyRequestFailed);
  }
  auto newBuf = IOBuf::createCombined(bound);
  auto ret = ZSTD_decompress(newBuf->writableBuffer(), bound, buf->data(), length);
  if (UNLIKELY(ZSTD_isError(ret))) {
    XLOGF(ERR, "decompress message error: {}, peer: {}", ZSTD_getErrorName(ret), tr->describe());
    tr->invalidate();
    return makeError(RPCCode::kVerifyRequestFailed);
  }
  newBuf->append(ret);
  buf = std::move(newBuf);
  compressedCount.addSample(1);
  compressedBytes.addSample(length);
  decompressedBytes.addSample(ret);
  return Void{};
}

}  // namespace hf3fs::net
