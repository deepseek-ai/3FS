#include "storage/service/ReliableForwarding.h"

#include <optional>

#include "common/app/ApplicationBase.h"
#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "fbs/storage/Common.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"
#include "storage/service/TargetMap.h"

namespace hf3fs::storage {
namespace {

monitor::OperationRecorder reliableForwardRecorder("storage.reliable_forward", std::nullopt, /*recordErrorCode=*/true);
monitor::OperationRecorder sycingReadRecorder("storage.syncing_read", std::nullopt, /*recordErrorCode=*/true);
monitor::OperationRecorder updateRemoteRecorder("storage.update_remote", std::nullopt, /*recordErrorCode=*/true);

monitor::CountRecorder forwardWriteBytes("storage.forward.write_bytes");
monitor::DistributionRecorder forwardWriteDist("storage.forward.write_dist");
monitor::CountRecorder forwardSyncingBytes("storage.forward.syncing_bytes");
monitor::DistributionRecorder forwardSyncingDist("storage.forward.syncing_dist");

bool isForwardingBackpressure(status_code_t code, bool resync) {
  return code == RPCCode::kRequestRefused || code == RPCCode::kRequestExpired ||
         (resync && code == StorageClientCode::kBandwidthThrottled);
}

bool isForwardingAdmissionRejection(status_code_t code, bool resync) {
  return code == StatusCode::kAccessDenied || isForwardingBackpressure(code, resync);
}

}  // namespace

using namespace std::chrono_literals;

Result<Void> ReliableForwarding::init() { return Void{}; }

Result<Void> ReliableForwarding::stopAndJoin() { return Void{}; }

CoTryTask<void> ReliableForwarding::retryResyncChunk(const Target &target,
                                                     const std::atomic<bool> &workerStopping,
                                                     folly::Function<CoTryTask<void>()> attempt) {
  const auto chain = target.vChainId;
  // Replication failure retries can use long delays. QoS capacity can free up as soon
  // as a single update completes, so retry it more promptly.
  ExponentialBackoffRetry retry(std::min(config_.retry_first_wait().asMs(), 100ms),
                                std::min(config_.retry_max_wait().asMs(), 1000ms),
                                config_.retry_total_time().asMs());
  const auto retryDeadline = retry.getStartTime() + retry.getMaxRetryTime();
  while (!workerStopping && !stopped_) {
    auto result = co_await attempt();
    if (result || !isForwardingBackpressure(result.error().code(), true)) {
      co_return result;
    }
    // The attempt has released the source chunk lock, channel, and RDMA scratch buffer.
    const auto delay = retry.getWaitTime();
    if (delay.count() == 0) {
      co_return result;
    }
    co_await components_.targetMap.waitForChainVersionChange(chain,
                                                             std::min(retryDeadline, SteadyClock::now() + delay));
    if (SteadyClock::now() >= retryDeadline) {
      co_return result;
    }

    auto current = components_.targetMap.getByChainId(chain);
    CO_RETURN_ON_ERROR(current);
    if ((*current)->storageTarget != target.storageTarget || !(*current)->successor || !target.successor ||
        (*current)->successor->targetInfo.targetId != target.successor->targetInfo.targetId ||
        (*current)->successor->targetInfo.publicState != target.successor->targetInfo.publicState) {
      co_return makeError(StorageClientCode::kRoutingVersionMismatch, "resync target changed between attempts");
    }
  }
  co_return makeError(RPCCode::kRequestRefused, "resync forwarding is stopping");
}

CoTask<IOResult> ReliableForwarding::forwardWithRetry(ServiceRequestContext &requestCtx,
                                                      const UpdateReq &req,
                                                      TargetPtr &target,
                                                      CommitContext &commitCtx,
                                                      bool allowOutdatedChainVer /* = true */,
                                                      std::optional<Duration> totalTime /* = std::nullopt */) {
  auto startTime = RelativeTime::now();
  auto recordGuard = reliableForwardRecorder.record();

  // A new route can change the successor. The local locks and prepared writes belong to the same target throughout.
  auto refreshTarget = [&]() -> Result<Void> {
    CHECK_RESULT(current, components_.targetMap.getByChainId(req.payload.key.vChainId, allowOutdatedChainVer));
    if (target && current->storageTarget != target->storageTarget) {
      return makeError(StorageClientCode::kRoutingError, "local storage target changed during forwarding");
    }
    target = std::move(current);
    return Void{};
  };

  ExponentialBackoffRetry retry(config_.retry_first_wait().asMs(),
                                config_.retry_max_wait().asMs(),
                                totalTime.value_or(config_.retry_total_time()).asMs());
  std::optional<IOResult> lastAdmissionRejection;
  for (uint32_t retryCount = 0; !stopped_; ++retryCount) {
    auto waitTime = retry.getWaitTime();
    if (waitTime.count() == 0 && lastAdmissionRejection) {
      recordGuard.reportWithCode(findBatchError(*lastAdmissionRejection)->code());
      co_return std::move(*lastAdmissionRejection);
    }

    auto targetResult = refreshTarget();
    if (UNLIKELY(targetResult.hasError())) {
      recordGuard.reportWithCode(targetResult.error().code());
      co_return list_make_error(req.payload, makeError(std::move(targetResult.error())));
    }

    const auto forwardedChain = target->vChainId;
    auto ioResult = co_await forward(req, retryCount, target, commitCtx, waitTime);
    if (LIKELY(bool(ioResult.lengthInfo))) {
      recordGuard.succ();
      co_return ioResult;
    }

    auto code = findBatchError(ioResult)->code();
    if (code == StorageCode::kNoSuccessorTarget) {
      recordGuard.succ();
      co_return ioResult;
    }

    const bool admissionRejected = isForwardingAdmissionRejection(code, req.options.fromResyncWorker);
    if (!allowOutdatedChainVer && req.options.fromResyncWorker && admissionRejected) {
      // The worker releases its source-side resources and retries only transient backpressure.
      recordGuard.reportWithCode(code);
      co_return ioResult;
    }

    if (!allowOutdatedChainVer && code == StorageClientCode::kRoutingVersionMismatch) {
      XLOGF(ERR,
            "forwarding routing version mismatch, req {}, target {}, result {}, elapsed {}",
            req,
            *target,
            ioResult,
            (RelativeTime::now() - startTime).asMs());
      recordGuard.reportWithCode(code);
      co_return ioResult;
    }

    if (shouldDiscardWrites(code)) {
      auto msg = fmt::format("successor rejected batch, req {}, target {}, result {}, elapsed {}",
                             req,
                             *target,
                             ioResult,
                             (RelativeTime::now() - startTime).asMs());
      if (code == StorageClientCode::kNoSpace) {
        XLOG(ERR, msg);
      } else {
        XLOG(WARN, msg);
      }
      recordGuard.reportWithCode(code);
      co_return ioResult;
    }

    // A successor normally refuses these before it prepares anything. Other errors can hide a commit down the chain.
    if (!admissionRejected && code != StorageClientCode::kRoutingVersionMismatch) {
      commitCtx.mayBeCommitted = true;
    }

    // A replica that already persisted the update retries in place within its forwarding budget.
    // An admission rejection can be returned as-is when that budget expires.
    if (!admissionRejected) {
      components_.refreshRoutingInfoFlag.fetch_add(1, std::memory_order_acq_rel);
    }

    if (waitTime.count() == 0) {
      XLOGF_IF(DFATAL,
               !admissionRejected && !requestCtx.debugFlags.faultInjectionEnabled(),
               "forwarding timeout with error, req {}, target {}, result {}, elapsed {}",
               req,
               *target,
               ioResult,
               (RelativeTime::now() - startTime).asMs());
      recordGuard.reportWithCode(code);
      co_return ioResult;
    }

    const auto checkInterval = config_.retry_first_wait().asMs();
    const bool rpcError = StatusCode::typeOf(code) == StatusCodeType::RPC;
    const auto delay = rpcError ? checkInterval : waitTime;
    XLOGF_IF(WARNING,
             !rpcError && !admissionRejected,
             "waiting before next retry, req {}, target {}, error {}, waitTime {}, elapsed {}",
             req,
             *target,
             ioResult,
             delay,
             (RelativeTime::now() - startTime).asMs());
    if (admissionRejected) {
      lastAdmissionRejection = std::move(ioResult);
    } else {
      lastAdmissionRejection.reset();
    }
    const auto deadline = SteadyClock::now() + delay;
    for (auto now = SteadyClock::now(); now < deadline && !stopped_; now = SteadyClock::now()) {
      auto current = refreshTarget();
      if (UNLIKELY(!current)) {
        recordGuard.reportWithCode(current.error().code());
        co_return list_make_error(req.payload, makeError(std::move(current.error())));
      }
      if (target->vChainId != forwardedChain || !target->successor) {
        break;
      }

      // Wake on publication, including a change between this lookup and registering the wait.
      // Bound each wait so shutdown and loss of a successor at the same version are still observed.
      co_await components_.targetMap.waitForChainVersionChange(forwardedChain,
                                                               std::min(deadline, now + std::max(1ms, checkInterval)));
    }
  }

  auto msg = fmt::format("req is refused because of stopping, req {}, target {}",
                         req,
                         target ? fmt::to_string(*target) : "null");
  XLOG(ERR, msg);
  recordGuard.reportWithCode(RPCCode::kRequestRefused);
  co_return list_make_error(req.payload, makeError(RPCCode::kRequestRefused, std::move(msg)));
}

CoTask<IOResult> ReliableForwarding::forward(const UpdateReq &req,
                                             uint32_t retryCount,
                                             TargetPtr &target,
                                             CommitContext &commitCtx,
                                             std::chrono::milliseconds timeout) {
  if (!target->successor.has_value()) {
    // use the latest chain version.
    LIST_FOREACH(commit, commitCtx) { commit->commitIO.commitChainVer = target->vChainId.chainVer; }
    co_return list_make_error(req.payload, makeError(StorageCode::kNoSuccessorTarget));
  }

  auto ioResult = co_await doForward(req, retryCount, *target, commitCtx, timeout);
  if (ioResult.lengthInfo) {
    LIST_FOREACH_ZIP(result, ioResult, commit, commitCtx) {
      commit->commitIO.commitVer = result->commitVer;
      // use successor's chain version.
      commit->commitIO.commitChainVer = result->commitChainVer;

      if (result->commitChainVer > target->vChainId.chainVer) {
        // the remote obtains a higher chain version, and the local need to obtain the latest version by retry.
        auto msg = fmt::format("the remote obtains a higher chain version {} > current {}, req {}",
                               commit->commitIO.commitChainVer,
                               target->vChainId.chainVer,
                               req);
        XLOGF(WARNING, "{}", msg);
        co_return list_make_error(req.payload, makeError(StorageCode::kChainVersionMismatch, std::move(msg)));
      }
    }
  }
  co_return ioResult;
}

CoTask<IOResult> ReliableForwarding::doForward(const UpdateReq &req,
                                               uint32_t retryCount,
                                               const Target &target,
                                               CommitContext &commitCtx,
                                               std::chrono::milliseconds timeout) {
  UpdateReq updateReq = req;
  updateReq.options.fromClient = false;
  updateReq.retryCount = retryCount;
  // A successor still behind this chain version follows the routing and serves the update.
  updateReq.chainRouting = target.chainRouting;
  if (config_.enable_write_rdma_buffer_check()) {
    // Forwarding uses a StorageMessenger, independently of StorageClient's config.
    // Preserve an inherited flag; the messenger derives timeout behavior from this request.
    BITFLAGS_SET(updateReq.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER);
  }

  auto isSyncing = target.successor->targetInfo.publicState == hf3fs::flat::PublicTargetState::SYNCING;
  if (isSyncing) {
    updateReq.options.isSyncing = true;
    if (updateReq.options.commitChainVer == 0) {
      updateReq.options.commitChainVer = target.vChainId.chainVer;
    }
  }

  // Without RDMA the successor cannot read the chunk from here, so its content is sent inline.
  bool sendInline = false;
  LIST_FOREACH(commit, commitCtx) {
    if (commit->fullImage) {
      auto addrs = target.getSuccessorAddrs();
      sendInline = addrs && std::none_of(addrs->begin(), addrs->end(), [](auto &addr) { return addr.isRDMA(); });
      break;
    }
  }

  auto needsSyncRead = [&](const UpdateIO &payload, const CommitContext &commit) {
    if (commit.fullImage) {
      return !payload.isRemove();
    }
    return isSyncing && !payload.isRemove() && !payload.isReadLock() &&
           (req.options.isSyncing || payload.isTruncate() || payload.isExtend() ||
            (payload.isWrite() && (payload.offset != 0 || payload.length != payload.chunkSize)));
  };
  BufferPool::PreAllocation preAllocation{};
  LIST_FOREACH_ZIP(payload, updateReq.payload, commit, commitCtx) {
    payload->rdmabuf = commit->remoteBuf;
    payload->key.vChainId.chainVer = target.vChainId.chainVer;
    commit->commitIO.isSyncing = isSyncing;
    if (payload->isReadLock()) {
      // The origin checked these conditions before any updates and retains the lock
      // through commit. A syncing successor may not have this chunk yet.
      payload->expectedTag = ETag{};
      payload->inlinebuf.data.clear();
    } else if ((isSyncing || commit->fullImage) && !payload->isRemove()) {
      // An ordinary overwrite can retain a suffix beyond the caller's chunkSize.
      // Size the full-image read and the successor's write from the prepared version.
      if (const auto *chunk = commit->chunk.chunk(); chunk && chunk->raw_meta().len > payload->chunkSize) {
        payload->chunkSize = std::max(chunk->raw_meta().len, chunk->capacity());
      }
    }

    if (needsSyncRead(*payload, *commit)) {
      if (commit->fullImage && payload->chunkSize <= 16_MB) {
        // Pack the chunks of a batch. A read can be rounded up past the chunk by less than a checksum fragment.
        preAllocation.add(std::min<uint32_t>(payload->chunkSize + 64_KB, 16_MB));
      } else if (payload->chunkSize <= 16_MB) {
        ++preAllocation.bufCount16MiB;
      } else {
        ++preAllocation.bufCount64MiB;
      }
    }
  }
  auto allocationResult = co_await components_.rdmabufPool.allocate(preAllocation.bufCount16MiB,
                                                                    preAllocation.bufCount64MiB,
                                                                    BufferPool::AllocationType::Update);
  if (UNLIKELY(!allocationResult)) {
    co_return list_make_error(req.payload, makeError(std::move(allocationResult.error())));
  }
  auto allocation = std::move(allocationResult.value());

  auto &storageOperator = components_.storageOperator;
  UserQosLimiter::DiskRatesSnapshot diskRates;
  bool chargeSyncReads = false;
  if (preAllocation.bufCount16MiB != 0 || preAllocation.bufCount64MiB != 0) {
    diskRates = storageOperator.userQosLimiter_.diskRatesSnapshot();
    chargeSyncReads =
        UserQosLimiter::rateEnabled(UserQosLimiter::Op::kRead, target.storageTarget->diskIndex(), diskRates);
  }

  LIST_FOREACH_ZIP(payload, updateReq.payload, commit, commitCtx) {
    if (needsSyncRead(*payload, *commit)) {
      auto recordGuard = sycingReadRecorder.record();

      // read the entire chunk.
      IOResult readResult;
      ReadIO readPayload;
      readPayload.key = payload->key;
      readPayload.offset = 0;
      readPayload.length = payload->chunkSize;
      BatchReadJob batch(readPayload, target.storageTarget.get(), readResult, payload->checksum.type);
      batch.setRecalculateChecksum();
      batch.front().state().chunkHolder.set(nullptr, commit->chunk.chunk());
      auto jobPtr = &batch.front();
      target.storageTarget->aioPrepareBatchRead(std::span(&jobPtr, 1));

      const auto &readState = jobPtr->state();
      if (UNLIKELY(!readState.preparedResult)) {
        recordGuard.reportWithCode(readState.preparedResult.error().code());
        co_return list_make_error(req.payload, makeError(readState.preparedResult.error()));
      }
      // Use the reserved buffer class even for short chunks. Fragment verification can
      // round the physical read past an exact-size chunk's last logical page.
      auto allocateResult = allocation.allocate(std::max(payload->chunkSize, jobPtr->alignedLength()));
      if (UNLIKELY(!allocateResult)) {
        recordGuard.reportWithCode(allocateResult.error().code());
        co_return list_make_error(req.payload, makeError(std::move(allocateResult.error())));
      }
      auto &readBuf = *allocateResult;
      jobPtr->state().localbuf = readBuf;
      // Replication reads the full image under the chunk locks after local persistence.
      // Charge its read rate here. Fair dispatch applies to client reads and writes.
      if (chargeSyncReads) {
        auto qosResult = co_await storageOperator.admitReadBatch(batch, req.userInfo, nullptr, diskRates);
        if (UNLIKELY(!qosResult)) {
          recordGuard.reportWithCode(qosResult.error().code());
          co_return list_make_error(req.payload, makeError(std::move(qosResult.error())));
        }
      }

      co_await components_.aioReadWorker.enqueue(&batch);
      co_await batch.complete();
      if (UNLIKELY(!readResult.lengthInfo)) {
        recordGuard.reportWithCode(readResult.lengthInfo.error().code());
        co_return list_make_error(req.payload, makeError(readResult.lengthInfo.error()));
      }

      const auto length = *readResult.lengthInfo;
      if (UNLIKELY(length != readState.chunkLen)) {
        recordGuard.reportWithCode(StorageCode::kBufferSizeExceeded);
        co_return list_make_error(req.payload,
                                  makeError(StorageCode::kBufferSizeExceeded,
                                            fmt::format("sync read for chunk {} returned {} of {} bytes",
                                                        payload->key.chunkId,
                                                        length,
                                                        readState.chunkLen)));
      }

      if (batch.front().inlineData()) {
        payload->flags = UpdateFlags::InlineChunk;
      } else if (commit->fullImage && !isSyncing) {
        // Replace the old version like a syncing write does, including a longer tail.
        payload->flags = UpdateFlags::PutChunk;
      }

      // clear the inline data since the update is built from full chunk read
      payload->inlinebuf.data.clear();

      payload->updateVer = readResult.updateVer;
      if (req.options.fromResyncWorker) {
        updateReq.options.commitChainVer = readResult.commitChainVer;
      }
      payload->offset = 0;
      payload->length = length;
      if (commit->fullImage && sendInline) {
        payload->rdmabuf = {};
        payload->inlinebuf.data.assign(readBuf.ptr(), readBuf.ptr() + length);
      } else {
        payload->rdmabuf = readBuf.first(length).toRemoteBuf();
      }
      payload->checksum = readResult.checksum;
      payload->updateType = UpdateType::WRITE;
      payload->accessTimestamp = readResult.accessTimestamp;

      auto &tag = readResult.etag;
      payload->desiredTag.assign(tag.begin(), tag.end());

      recordGuard.succ();
    } else if (isSyncing && !payload->isRemove() && !payload->isReadLock() && commit->chunk.chunk() == nullptr) {
      auto chunkResult = target.storageTarget->queryChunk(payload->key.chunkId);
      if (UNLIKELY(!chunkResult)) {
        XLOGF(ERR, "forward query chunk failed, req {}, error {}", updateReq, chunkResult.error());
        co_return list_make_error(req.payload, makeError(std::move(chunkResult.error())));
      }
      payload->updateVer = chunkResult->updateVer;
    }
  }

  auto recordGuard = updateRemoteRecorder.record();
  auto addrResult = target.getSuccessorAddrs();
  if (UNLIKELY(!addrResult)) {
    XLOGF(ERR, "target forward addr invalid, target {}", target);
    recordGuard.reportWithCode(addrResult.error().code());
    co_return list_make_error(req.payload, makeError(std::move(addrResult.error())));
  }
  net::UserRequestOptions reqOptions;
  reqOptions.timeout = Duration{timeout};
  auto updateResult = co_await components_.messenger.update(*addrResult, updateReq, &reqOptions);
  if (UNLIKELY(!updateResult)) {
    auto code = updateResult.error().code();
    // Endpoint failover is handled inside the net layer (per-address health).
    XLOGF_IF(ERR,
             !isForwardingAdmissionRejection(code, req.options.fromResyncWorker),
             "forward timeout, req {}, target {}, result {}",
             updateReq,
             target,
             updateResult);
    recordGuard.reportWithCode(code);
    co_return list_make_error(req.payload, makeError(std::move(updateResult.error())));
  }
  auto reqLen = list_length(req.payload);
  auto resultLen = list_length(updateResult->result);
  if (UNLIKELY(reqLen != resultLen)) {
    XLOGF(DFATAL,
          "forward result length mismatch, req length {}, result length {}, req {}, target {}, result {}",
          reqLen,
          resultLen,
          req,
          target,
          updateResult->result);
    recordGuard.reportWithCode(StatusCode::kFoundBug);
    co_return list_make_error(req.payload, makeError(StatusCode::kFoundBug, "forward result length mismatch"));
  }

  const auto *error = findBatchError(updateResult->result);
  if (LIKELY(!error)) {
    if (target.vChainId.chainVer < updateResult->result.commitChainVer) {
      auto msg = fmt::format("chain version local < remote, req {} local {} remote {}",
                             updateReq,
                             target,
                             updateResult->result);
      XLOG(ERR, msg);
      recordGuard.reportWithCode(StorageCode::kChainVersionMismatch);
      co_return list_make_error(req.payload, makeError(StorageCode::kChainVersionMismatch, std::move(msg)));
    }

    auto tag = monitor::instanceTagSet(fmt::format("{}", target.targetId));
    LIST_FOREACH_ZIP(result, updateResult->result, payload, req.payload) {
      if (payload->isReadLock()) {
        continue;
      }
      auto length = *result->lengthInfo;
      if (isSyncing) {
        result->updateVer = payload->updateVer;
        forwardSyncingBytes.addSample(length, tag);
        forwardSyncingDist.addSample(length, tag);
      } else {
        forwardWriteBytes.addSample(length, tag);
        forwardWriteDist.addSample(length, tag);
      }
    }

    recordGuard.succ();
  } else {
    auto code = error->code();
    recordGuard.reportWithCode(code);
    const auto &routing = updateResult->chainRouting;
    if (code == StorageClientCode::kRoutingVersionMismatch && routing &&
        routing->vChainId.chainId == target.vChainId.chainId) {
      // The successor runs a newer version of this chain. Follow it unless local routing caught
      // up while the update was in flight: the retry then resolves its successor again.
      components_.followChainRouting(*routing, "successor_chain_version_newer");
    }
    XLOGF_IF(ERR,
             !isForwardingAdmissionRejection(code, req.options.fromResyncWorker),
             "forward failed, req {}, target {}, result {}",
             updateReq,
             target,
             updateResult->result);
    LIST_FOREACH_ZIP(result, updateResult->result, payload, updateReq.payload) {
      if (result->lengthInfo) {
        result->lengthInfo = makeError(StorageCode::kAbortedByBatch);
        continue;
      }
      auto errorCode = result->lengthInfo.error().code();
      if (errorCode == StorageCode::kChecksumMismatch) {
        auto reqChecksum = payload->checksum;
        const uint8_t *dataPtr = nullptr;
        if (payload->rdmabuf.addr() != 0) {
          dataPtr = (const uint8_t *)payload->rdmabuf.addr();
        } else if (!payload->inlinebuf.data.empty()) {
          dataPtr = payload->inlinebuf.data.data();
        }
        if (dataPtr != nullptr) {
          ChecksumInfo realChecksum = ChecksumInfo::create(reqChecksum.type, dataPtr, payload->length);
          if (reqChecksum != realChecksum) {
            const auto eventChainId = payload->key.vChainId.chainId;
            const auto eventChunkId = payload->key.chunkId;
            const auto eventLength = payload->length;
            auto suppressFatalEvent = ImportantEvent::reportAndSuppressFatalNoexcept(
                ImportantEvent::Type::WriteChecksumMismatch,
                "reliable_forwarding",
                [&](ImportantEvent &event) {
                  event.addField("operation", "forward_payload_validation")
                      .addField("target_id", fmt::format("{}", target.targetId))
                      .addField("chain_id", eventChainId.toUnderType())
                      .addField("disk_index", target.diskIndex)
                      .addField("target_path", target.path.string())
                      .addField("chunk_id", fmt::format("{}", eventChunkId))
                      .addField("length", eventLength)
                      .addField("expected_checksum", fmt::format("{}", reqChecksum))
                      .addField("actual_checksum", fmt::format("{}", realChecksum))
                      .addMetricTag(monitor::TagKey::kTag, "forward_payload_validation");
                });
            XLOGF(DFATAL,
                  "local payload is corrupted local {} != client {}, req: {}, kill self...",
                  realChecksum,
                  reqChecksum,
                  req);
            ApplicationBase::handleSignal(SIGUSR2);
          }
        }
      }
    }
  }
  co_return updateResult->result;
}

}  // namespace hf3fs::storage
