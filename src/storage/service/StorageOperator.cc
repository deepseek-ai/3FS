#include "storage/service/StorageOperator.h"

#include <algorithm>
#include <boost/range/adaptor/reversed.hpp>
#include <fmt/format.h>
#include <folly/Likely.h>
#include <folly/ScopeGuard.h>
#include <folly/container/Enumerate.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "common/monitor/Recorder.h"
#include "common/net/MessageHeader.h"
#include "common/net/RDMAControl.h"
#include "common/net/RequestOptions.h"
#include "common/net/RequestStatus.h"
#include "common/serde/Serde.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/SemaphoreGuard.h"
#include "common/utils/ZSTD.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"
#include "storage/aio/BatchReadJob.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"
#include "storage/service/HotChunkCache.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {
struct QosDiskCharge {
  uint32_t diskIndex{};
  uint64_t bytes{};
  uint64_t ios{};
};

namespace {

// Bound how much fragment verification and copying a batch can do on a read-pool thread.
constexpr auto kReadPoolCacheBytes = 1_MB;

monitor::OperationRecorder storageReadPrepareTarget{"storage.read_prepare_target",
                                                    std::nullopt,
                                                    /*recordErrorCode=*/true};
monitor::OperationRecorder storageReadPrepareBuffer{"storage.read_prepare_buffer",
                                                    std::nullopt,
                                                    /*recordErrorCode=*/true};
monitor::OperationRecorder storageReadPrepareMeta{"storage.read_prepare_meta"};
monitor::OperationRecorder storageAioEnqueueRecoder{"storage.aio_enqueue"};

monitor::OperationRecorder storageWaitAioRecoder{"storage.wait_aio"};
monitor::OperationRecorder storageApplyTransmissionRecorder{"storage.apply_transmission"};
monitor::OperationRecorder storageWaitSemRecoder{"storage.wait_sem", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageWaitBatchRecoder{"storage.wait_batch"};
monitor::OperationRecorder storageWaitPostRecoder{"storage.wait_post", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageWaitAioAndPostRecoder{"storage.wait_aio_and_post",
                                                        std::nullopt,
                                                        /*recordErrorCode=*/true};

monitor::DistributionRecorder storageReqReadSize{"storage.req_read.size"};
monitor::CountRecorder storageReadCount{"storage.read.count"};
monitor::CountRecorder storageReadBytes{"storage.read.bytes"};
monitor::CountRecorder storageVerifyBytes{"storage.verify.bytes"};
monitor::LambdaRecorder storageReadAvgBytes{"storage.read.avg_bytes"};
monitor::CountRecorder storageReadNicThrottledCount{"storage.read.nic_throttled"};
monitor::CountRecorder rdmaWriteBytesRecorder{"storage.rdma_write.bytes"};
monitor::CountRecorder rdmaPullBytesRecorder{"storage.rdma_pull.bytes"};

monitor::CountRecorder storageWriteBytes{"storage.req_write.bytes"};
monitor::CountRecorder storageWriteCount{"storage.req_write.count"};

monitor::CountRecorder storageUpdateBytes{"storage.req_update.bytes"};
monitor::CountRecorder storageUpdateWriteCount{"storage.req_update.count"};

monitor::OperationRecorder storageUserQosWaitRecorder{"storage.qos_wait"};
monitor::CountRecorder storageUserQosWaitBytes{"storage.qos_wait.bytes"};
monitor::CountRecorder storageUserQosRejectedCount{"storage.qos_rejected"};

monitor::CountRecorder storageTotalWriteBytes{"storage.write.bytes"};

monitor::OperationRecorder storageHandleUpdateRecorder{"storage.handle_update", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageUpdateCleanupRecorder{"storage.update_cleanup"};
const monitor::TagSet opContextsCleanupTag{{monitor::TagKey::kTag, "op_contexts"}};
const monitor::TagSet bufferReleaseTag{{monitor::TagKey::kTag, "buffer_release"}};
const monitor::TagSet traceReleaseTag{{monitor::TagKey::kTag, "trace_release"}};
const monitor::TagSet commitContextsCleanupTag{{monitor::TagKey::kTag, "commit_contexts"}};
const monitor::TagSet chunkUnlockTag{{monitor::TagKey::kTag, "chunk_unlock"}};
const monitor::TagSet targetReplaceTag{{monitor::TagKey::kTag, "target_replace"}};
const monitor::TagSet cacheInvalidateTag{{monitor::TagKey::kTag, "cache_invalidate"}};
monitor::OperationRecorder storageDoUpdateRecoder{"storage.do_update", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageWriteWaitSemRecoder{"storage.write_wait_sem", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageWriteWaitPostRecoder{"storage.write_wait_post",
                                                       std::nullopt,
                                                       /*recordErrorCode=*/true};
monitor::OperationRecorder storageWritePrepareBufferRecorder{"storage.write_prepare_buffer",
                                                             std::nullopt,
                                                             /*recordErrorCode=*/true};
monitor::OperationRecorder storageWriteCheckBufferRecorder{"storage.write_check_buffer",
                                                           std::nullopt,
                                                           /*recordErrorCode=*/true};
monitor::OperationRecorder storageResolvePendingRecorder{"storage.resolve_pending_update",
                                                         std::nullopt,
                                                         /*recordErrorCode=*/true};
monitor::OperationRecorder storageDoPersistRecoder{"storage.do_persist", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageDoCommitRecoder{"storage.do_commit", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageDoQueryRecoder{"storage.do_query", std::nullopt, /*recordErrorCode=*/true};
monitor::CountRecorder storageNumChunksInQueryRes{"storage.do_query.num_chunks"};
monitor::OperationRecorder waitChunkLockRecorder{"storage.wait_chunk_lock"};
monitor::OperationRecorder storageDoTruncateRecoder{"storage.do_truncate", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageDoRemoveRecoder{"storage.do_remove", std::nullopt, /*recordErrorCode=*/true};
monitor::CountRecorder storageNumChunksRemoved{"storage.do_remove.num_chunks"};
monitor::CountRecorder sweptBlobs{"blob_dir.removed_blobs", monitor::instanceTagSet("sweep_dir")};
monitor::CountRecorder sweptBlobBytes{"blob_dir.removed_blob_bytes", monitor::instanceTagSet("sweep_dir")};
monitor::OperationRecorder syncStartRecorder{"storage.sync_start", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder syncScanRecorder{"storage.sync_scan", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder syncStartSerializeMetadataRecorder{"storage.sync_start.serialize_metadata"};
monitor::OperationRecorder syncStartCompressMetadataRecorder{"storage.sync_start.compress_metadata",
                                                             std::nullopt,
                                                             /*recordErrorCode=*/true};
monitor::OperationRecorder syncStartRdmaPullRecorder{"storage.sync_start.rdma_pull",
                                                     std::nullopt,
                                                     /*recordErrorCode=*/true};
monitor::OperationRecorder syncDoneRecorder{"storage.sync_done", std::nullopt, /*recordErrorCode=*/true};

monitor::OperationRecorder storageReqRemoveChunksRecoder{"storage.req_remove_chunks",
                                                         std::nullopt,
                                                         /*recordErrorCode=*/true};
monitor::OperationRecorder storageRemoveRangeRecoder{"storage.remove_range", std::nullopt, /*recordErrorCode=*/true};

monitor::OperationRecorder storageListChunksRecoder{"storage.list_chunks", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageListChunksByTimestampRecoder{"storage.list_chunks_by_timestamp",
                                                               std::nullopt,
                                                               /*recordErrorCode=*/true};

monitor::OperationRecorder storageReqCopyRecorder{"storage.req_copy", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageDoCopyRecorder{"storage.do_copy", std::nullopt, /*recordErrorCode=*/true};
monitor::CountRecorder storageCopyBytes{"storage.req_copy.bytes"};

const char *qosOpName(UserQosLimiter::Op op) { return op == UserQosLimiter::Op::kRead ? "read" : "write"; }

bool isNamedBlobDirIndex(std::string_view id) {
  // [type][subtype][8-byte inode][name length][name]. Commit markers have name length zero.
  constexpr size_t overhead = 11;
  return id.size() > overhead && uint8_t(id[0]) == uint8_t(ChunkIdPrefix::BlobDirIndex) &&
         uint8_t(id[1]) == uint8_t(DataChunkSubtype::BlobDir) && uint8_t(id[overhead - 1]) == id.size() - overhead;
}

uint64_t sweptBlobLength(std::string_view record) {
  // BlobIndex freezes its first field as a Varint64 logical length. Read just that field
  // within its serde table, including for records with appended layout/version fields.
  serde::In<std::string_view> input(record);
  auto table = input.parseTable();
  Varint64 length{};
  if (table && *table && serde::deserialize(length, *table)) return length.value;
  return 0;
}

QosDiskCharge writeDiskCharge(const UpdateIO &batch, uint32_t diskIndex) {
  QosDiskCharge charge{.diskIndex = diskIndex};
  LIST_FOREACH(payload, batch) {
    if (payload->isWrite()) {
      charge.bytes += payload->length;
      ++charge.ios;
    }
  }
  return charge;
}

const char *qosPriorityName(UserQosLimiter::Priority priority) {
  switch (priority) {
    case UserQosLimiter::Priority::kHigh:
      return "high";
    case UserQosLimiter::Priority::kMedium:
      return "medium";
    case UserQosLimiter::Priority::kLow:
      return "low";
  }
  __builtin_unreachable();
}

// Measure only time spent at QoS gates. Lock, buffer and network waits between
// rate admission and physical dispatch have separate lifetimes.
class QosWait {
 public:
  QosWait(UserQosLimiter::Op op,
          UserQosLimiter::Priority priority,
          flat::Uid uid,
          std::span<const QosDiskCharge> charges,
          const serde::CallContext *ctx)
      : op_(qosOpName(op)),
        class_(qosPriorityName(priority)),
        uid_(uid),
        charges_(charges),
        ctx_(ctx) {}

  void observe() {
    if (!guard_) {
      tag_ = monitor::instanceTagSet(fmt::format("{}-{}", uid_.toUnderType(), op_));
      tag_.addTag(monitor::TagKey::kTag, class_);
      guard_.emplace(storageUserQosWaitRecorder.record(tag_));
    }
  }

  // Keep one sample per request while dropping the current-wait gauge between gates.
  void pause() {
    if (guard_) {
      priorWait_ = guard_->ellipse();
      guard_->dismiss();
      guard_.reset();
    }
  }

  ~QosWait() {
    if (guard_ || priorWait_) {
      auto elapsed = priorWait_.value_or(Duration::zero());
      if (guard_) {
        elapsed += guard_->ellipse();
      } else {
        guard_.emplace(storageUserQosWaitRecorder.record(tag_));
      }
      guard_->reportWithLatency(admitted ? StatusCode::kOK : StatusCode::kUnknown, elapsed);
      uint64_t bytes = 0;
      for (const auto &charge : charges_) {
        bytes += charge.bytes;
      }
      storageUserQosWaitBytes.addSample(bytes, tag_);
    }
  }

  auto throttled(std::string reason) const {
    auto tag = monitor::instanceTagSet(op_);
    tag.addTag(monitor::TagKey::kTag, class_);
    storageUserQosRejectedCount.addSample(1, tag);
    auto msg = fmt::format("user QoS refuses {} from uid {} ({}): {}", op_, uid_, class_, reason);
    XLOG(WARN, msg);
    return makeError(StorageClientCode::kBandwidthThrottled, std::move(msg));
  }

  // Reserve on each disk and sleep once for the longest delay.
  template <typename Admit>
  CoTryTask<void> reserveRates(Duration maxWait, Admit admit) {
    auto delay = Duration::zero();
    for (const auto &charge : charges_) {
      auto wait = admit(charge);
      if (!wait) {
        co_return throttled(fmt::format("disk {} budget exhausted, expected wait > {}", charge.diskIndex, maxWait));
      }
      delay = std::max(delay, *wait);
    }
    if (delay > Duration::zero()) {
      const auto remaining = ctx_ ? ctx_->remainingTime() : std::nullopt;
      if (remaining && *remaining <= delay) {
        co_return makeError(RPCCode::kRequestExpired, "request expires during user QoS wait");
      }
      observe();
      co_await folly::coro::sleep(delay);
      if (ctx_ && ctx_->isExpired()) {
        co_return makeError(RPCCode::kRequestExpired, "request expired during user QoS wait");
      }
    }
    co_return Void{};
  }

  bool admitted = false;

 private:
  const char *op_;
  const char *class_;
  flat::Uid uid_;
  std::span<const QosDiskCharge> charges_;
  const serde::CallContext *ctx_;
  std::optional<Duration> priorWait_;
  monitor::TagSet tag_;
  std::optional<monitor::OperationRecorder::Guard> guard_;
};

// Called at the resource's original destruction point, including on early returns.
// Move ownership into the measured scope so the real destructor finishes before
// reporting success. The original object must be inert after being moved from.
template <typename T>
void recordUpdateCleanup(T &resource, const monitor::TagSet &tag) {
  auto guard = storageUpdateCleanupRecorder.record(tag);
  { auto releasing = std::move(resource); }
  guard.succ();
}

Result<Void> validateReadLockParameters(const UpdateIO &io) {
  std::string invalidFields;
  auto reject = [&](std::string_view field, bool nonDefault) {
    if (nonDefault) {
      if (!invalidFields.empty()) {
        invalidFields += ", ";
      }
      invalidFields += field;
    }
  };
  reject("offset", io.offset != 0);
  reject("length", io.length != 0);
  reject("chunkSize", io.chunkSize != 0);
  reject("updateVer", io.updateVer != 0);
  // valid() only checks the address. A length or rkey without an address is also
  // a misplaced write parameter, even though the descriptor cannot perform IO.
  reject("rdmabuf", io.rdmabuf != net::RDMARemoteBuf{});
  reject("desiredTag", !io.desiredTag.empty());
  reject("checksum", io.checksum != ChecksumInfo{});
  reject("maxAccessTimestamp", io.maxAccessTimestamp != 0);
  reject("accessTimestamp", io.accessTimestamp != AccessTimestamp{});
  reject("flags", !!(io.flags & ~UpdateFlags::FromBlobClient));
  if (!invalidFields.empty()) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("READ_LOCK for chunk {} rejects non-default write/update fields: {}. "
                                 "Reset these fields to their defaults; flags may contain only FromBlobClient.",
                                 io.key.chunkId,
                                 invalidFields));
  }
  return Void{};
}

}  // namespace

struct PendingFairDispatch {
  std::vector<QosDiskCharge> charges;
  UserQosLimiter::Budget budget;
  UserQosLimiter::DiskRatesSnapshot diskRates;
  std::optional<QosWait> wait;
};

Result<Void> StorageOperator::init(uint32_t numberOfDisks) {
  storageReadAvgBytes.setLambda([&] {
    auto totalReadBytes = totalReadBytes_.exchange(0);
    auto totalReadIOs = totalReadIOs_.exchange(0);
    return totalReadBytes / std::max(1ul, totalReadIOs);
  });

  if (!storageEventTrace_.open()) {
    XLOGF(CRITICAL, "Failed to open trace log in directory: {}", config_.event_trace_log().trace_file_dir());
    return makeError(StorageCode::kStorageInitFailed);
  }

  std::vector<std::string> diskModels;
  diskModels.reserve(numberOfDisks);
  for (const auto &disk : components_.storageTargets.diskInfos()) {
    diskModels.push_back(disk.manufacturer);
  }
  diskModels.resize(numberOfDisks);
  userQosLimiter_.init(config_.user_qos(), std::move(diskModels), components_.storageTargets.diskMediaTypes());

  return updateWorker_.start(numberOfDisks);
}

Result<Void> StorageOperator::stopAndJoin() {
  storageReadAvgBytes.reset();
  updateWorker_.stopAndJoin();
  storageEventTrace_.close();
  return Void{};
}

Result<TargetPtr> StorageOperator::getHeadForWrite(VersionedChainId requested, const Target *admitted) {
  auto map = components_.targetMap.snapshot();
  bool needsRefresh = false;
  auto result = map->getByChainId(requested, TargetMap::VersionCheck::AllowOlderRequest, &needsRefresh);
  // Schedule once per RPC, including a mismatch first observed after taking the chunk locks.
  if (needsRefresh && (!admitted || admitted->vChainId == requested)) {
    components_.triggerRoutingInfoRefresh("chain_version_stale");
  }
  RETURN_ON_ERROR(result);
  const auto &target = **result;
  if (!target.isHead || (admitted && target.storageTarget != admitted->storageTarget)) {
    const auto code =
        target.vChainId == requested ? StorageClientCode::kRoutingError : StorageClientCode::kRoutingVersionMismatch;
    const auto reason = target.isHead ? "head target changed while acquiring chunk locks" : "target is not head";
    return makeError(code,
                     fmt::format("cannot serve write for {} on target {} at {}: {}",
                                 requested,
                                 target.targetId,
                                 target.vChainId,
                                 reason));
  }
  return TargetPtr(std::move(map), *result);
}

Result<TargetPtr> StorageOperator::getTargetForUpdate(const ServiceRequestContext &requestCtx, const UpdateReq &req) {
  const auto requested = req.payload.key.vChainId;
  auto map = components_.targetMap.snapshot();
  bool localStale = false;
  auto target = map->getByChainId(requested, false, &localStale);
  if (UNLIKELY(localStale)) {
    map.reset();
    // The ACL grants admin access to all hosts when disabled. Verify the control connection's
    // peer against registered storage nodes before accepting its routing.
    const auto *ctx = requestCtx.callContext;
    if (req.chainRouting && req.chainRouting->vChainId == requested && ctx &&
        ctx->peerAccessLevel() == net::AccessLevel::kAdmin && registeredStoragePeer(*ctx)) {
      components_.followChainRouting(*req.chainRouting, "chain_version_stale");
    } else {
      components_.triggerRoutingInfoRefresh("chain_version_stale");
    }
    map = components_.targetMap.snapshot();
    target = map->getByChainId(requested, false);
  }
  RETURN_ON_ERROR(target);
  return TargetPtr(std::move(map), *target);
}

CoTryTask<void> StorageOperator::admitReadBatch(BatchReadJob &batch,
                                                const flat::UserInfo &userInfo,
                                                PendingFairDispatch *pending,
                                                UserQosLimiter::DiskRatesSnapshot diskRates,
                                                const serde::CallContext *callContext) {
  robin_hood::unordered_map<uint32_t, size_t> chargeIndex;
  std::vector<QosDiskCharge> diskCharges;
  for (AioReadJobIterator it(&batch); it; it++) {
    auto &state = it->state();
    if (state.preparedResult.hasError() || state.cacheEntry || it->inlineData() || state.dataLength == 0) {
      continue;
    }
    const auto diskIndex = state.storageTarget->diskIndex();
    if (!UserQosLimiter::rateEnabled(UserQosLimiter::Op::kRead, diskIndex, diskRates)) {
      continue;
    }
    state.preparedResult = it->prepareReadSegments();
    if (state.preparedResult.hasError()) {
      continue;
    }
    auto [iter, inserted] = chargeIndex.try_emplace(diskIndex, diskCharges.size());
    if (inserted) {
      diskCharges.push_back(QosDiskCharge{.diskIndex = diskIndex});
    }
    auto &charge = diskCharges[iter->second];
    for (const auto &segment : state.readSegments) {
      charge.bytes += segment.length;
    }
    charge.ios += state.readSegments.size();
  }
  co_return co_await userQosAdmission(UserQosLimiter::Op::kRead,
                                      userInfo,
                                      diskCharges,
                                      pending,
                                      std::move(diskRates),
                                      callContext);
}

CoTryTask<void> StorageOperator::userQosAdmission(UserQosLimiter::Op op,
                                                  const flat::UserInfo &userInfo,
                                                  std::span<const QosDiskCharge> charges,
                                                  PendingFairDispatch *pending,
                                                  UserQosLimiter::DiskRatesSnapshot diskRates,
                                                  const serde::CallContext *callContext) {
  const auto &qosConfig = config_.user_qos();
  if (charges.empty()) {
    co_return Void{};
  }

  const auto uid = userInfo.uid.toUnderType();
  const auto priority = UserQosLimiter::classify(qosConfig, uid);
  const auto remainingTime = callContext != nullptr ? callContext->remainingTime() : std::nullopt;
  auto budget = UserQosLimiter::makeBudget(qosConfig, priority, remainingTime);
  const auto budgetForDisk = [&](uint32_t diskIndex) {
    return UserQosLimiter::budgetForDisk(budget, op, diskIndex, diskRates);
  };
  if (!pending || qosConfig.low_fair_queue_depth() == 0 || priority != UserQosLimiter::Priority::kLow) {
    QosWait wait(op, priority, userInfo.uid, charges, callContext);
    auto result = co_await wait.reserveRates(budget.maxWait, [&](const QosDiskCharge &charge) {
      return userQosLimiter_
          .admit(op, priority, charge.diskIndex, charge.bytes, charge.ios, budgetForDisk(charge.diskIndex), uid);
    });
    wait.admitted = bool(result);
    co_return result;
  }

  // Enforce the per-uid cap before reserving buffers or locking chunks. Shared rate
  // tokens are reserved only after the fair scheduler selects ready disk work.
  pending->charges.assign(charges.begin(), charges.end());
  auto &wait = pending->wait.emplace(op, priority, userInfo.uid, pending->charges, callContext);
  const auto hasPerUidCap = [&](const QosDiskCharge &charge) {
    const auto diskBudget = budgetForDisk(charge.diskIndex);
    return diskBudget.userBytesPerSec || diskBudget.userIops;
  };
  if (budget.userBandwidthRatio != 0 && std::ranges::any_of(charges, hasPerUidCap)) {
    const auto started = RelativeTime::now();
    auto result = co_await wait.reserveRates(budget.maxWait, [&](const QosDiskCharge &charge) {
      return userQosLimiter_
          .admitUser(op, uid, charge.diskIndex, charge.bytes, charge.ios, budgetForDisk(charge.diskIndex));
    });
    CO_RETURN_ON_ERROR(result);
    budget.maxWait = std::max(Duration::zero(), budget.maxWait - (RelativeTime::now() - started));
  }
  pending->budget = budget;
  pending->diskRates = std::move(diskRates);
  wait.pause();
  wait.admitted = true;
  co_return Void{};
}

CoTryTask<UserQosFairQueue::Permit> StorageOperator::dispatchUserQos(UserQosLimiter::Op op,
                                                                     const flat::UserInfo &userInfo,
                                                                     PendingFairDispatch &pending,
                                                                     const serde::CallContext *callContext) {
  const auto &qosConfig = config_.user_qos();
  const auto &charges = pending.charges;
  auto budget = pending.budget;
  const auto budgetForDisk = [&](uint32_t diskIndex) {
    return UserQosLimiter::budgetForDisk(budget, op, diskIndex, pending.diskRates);
  };
  const auto uid = userInfo.uid.toUnderType();
  constexpr auto priority = UserQosLimiter::Priority::kLow;
  auto &wait = *pending.wait;
  wait.admitted = false;
  SCOPE_EXIT { pending.wait.reset(); };
  if (const auto remaining = callContext ? callContext->remainingTime() : std::nullopt) {
    if (*remaining <= Duration::zero()) {
      co_return makeError(RPCCode::kRequestExpired, "request expired before user QoS dispatch");
    }
    budget.maxWait = std::min(budget.maxWait, *remaining * 0.8);
  }
  const auto started = RelativeTime::now();
  std::vector<UserQosFairQueue::Charge> fairCharges;
  fairCharges.reserve(charges.size());
  for (const auto &charge : charges) {
    fairCharges.push_back({charge.diskIndex,
                           UserQosLimiter::fairCost(charge.bytes, charge.ios, budgetForDisk(charge.diskIndex)),
                           charge.ios});
  }
  auto permit = co_await userQosFairQueue_.acquire(uid,
                                                   std::move(fairCharges),
                                                   qosConfig.low_fair_queue_depth(),
                                                   qosConfig.low_fair_queue_max_pending_per_uid(),
                                                   budget.maxWait,
                                                   [&]() noexcept { wait.observe(); });
  if (callContext && callContext->isExpired()) {
    co_return makeError(RPCCode::kRequestExpired, "request expired during user QoS fair admission");
  }
  if (!permit) {
    co_return wait.throttled("fair queue full or wait bound exceeded");
  }
  budget.maxWait = std::max(Duration::zero(), budget.maxWait - (RelativeTime::now() - started));
  auto result = co_await wait.reserveRates(budget.maxWait, [&](const QosDiskCharge &charge) {
    return userQosLimiter_
        .admitClass(op, priority, charge.diskIndex, charge.bytes, charge.ios, budgetForDisk(charge.diskIndex));
  });
  CO_RETURN_ON_ERROR(result);
  wait.admitted = true;
  co_return std::move(*permit);
}

CoTryTask<BatchReadRsp> StorageOperator::batchRead(const BatchReadReq &req, serde::CallContext &ctx) {
  XLOGF(DBG5, "Received batch read request {} with tag {} and {} IOs", fmt::ptr(&req), req.tag, req.payloads.size());

  if (UNLIKELY(req.payloads.empty())) {
    co_return BatchReadRsp{.tag = req.tag};
  }
  auto debugFlags = req.debugFlags;

  auto tags = monitor::instanceTagSet(std::to_string(req.userInfo.uid));
  if (req.retryCount) {
    tags.addTag(monitor::TagKey::kTag, "retry");
  }

  auto allocation = BufferPool::Allocation{};
  const bool pullRequested = req.rdmaPull.valid();
  uint64_t pullCapacity = 0;
  if (UNLIKELY(pullRequested && (!req.rdmaPull.explicitDestinationLayout ||
                                 BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT)))) {
    co_return makeError(StatusCode::kInvalidArg, "invalid batchRead RDMA pull request");
  }
  for (const auto &payload : req.payloads) {
    if (UNLIKELY(payload.useRDMAPull() && (!pullRequested || payload.rdmabuf.valid()))) {
      co_return makeError(StatusCode::kInvalidArg, "invalid per-IO batchRead RDMA pull request");
    }
    if (UNLIKELY(pullRequested && payload.rdmabuf.valid())) {
      co_return makeError(StatusCode::kInvalidArg, "batchRead RDMA pull request contains legacy RDMA buffer");
    }
    if (payload.useRDMAPull()) {
      if (UNLIKELY(std::numeric_limits<uint64_t>::max() - pullCapacity < payload.length)) {
        co_return makeError(StatusCode::kInvalidArg, "batchRead RDMA pull size overflow");
      }
      pullCapacity += payload.length;
    }
  }
  if (pullRequested) {
    auto maxPullBytes =
        std::min<uint64_t>(req.rdmaPull.maxTotalBytes, components_.config.rdma_pull().max_transfer_size());
    if (UNLIKELY(pullCapacity > maxPullBytes)) {
      co_return makeError(StatusCode::kInvalidArg, "batchRead RDMA pull exceeds transfer limit");
    }
  }
  BatchReadRsp rsp;
  rsp.results.resize(req.payloads.size());
  BatchReadJob batch(req.payloads, rsp.results, req.checksumType);

  if (BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::FORCE_VERIFY_CHECKSUM)) {
    batch.setRecalculateChecksum();
  }
  if (req.retryCount > 0 || config_.verify_all_fragments()) {
    batch.setVerifyAllFragments();
  }
  batch.setCheckFragmentChecksums(config_.check_fragment_checksums());

  auto snapshot = components_.targetMap.snapshot();
  auto featureFlags = req.featureFlags;
  auto jobSplitSize = config_.batch_read_job_split_size();
  auto ignoreChainVersion = config_.batch_read_ignore_chain_version();
  const auto bypassDiskIO = BITFLAGS_CONTAIN(featureFlags, FeatureFlags::BYPASS_DISKIO);
  const auto bypassRdmaXmit = BITFLAGS_CONTAIN(featureFlags, FeatureFlags::BYPASS_RDMAXMIT);
  const auto readUncommitted = bypassDiskIO && bypassRdmaXmit;
  const auto updateAccessTsPrimary = BITFLAGS_CONTAIN(featureFlags, FeatureFlags::UPDATE_ACCESS_TS_PRIMARY);
  const auto updateAccessTsSecondary = BITFLAGS_CONTAIN(featureFlags, FeatureFlags::UPDATE_ACCESS_TS_SECONDARY);

  // 1. prepare target.
  auto prepareTargetRecordGuard = storageReadPrepareTarget.record();
  std::vector<std::vector<AioReadJob *>> chainReadJobs;
  robin_hood::unordered_map<const Target *, size_t> chainReadJobIndex;
  for (AioReadJobIterator it(&batch); it; it++) {
    // get target for batch read, need check public and local state.
    auto targetResult = FAULT_INJECTION_POINT(
        debugFlags.injectServerError(),
        makeError(StorageCode::kChainVersionMismatch),
        components_.targetMap.getByChainId(snapshot, it->readIO().key.vChainId, ignoreChainVersion));
    if (UNLIKELY(!targetResult)) {
      auto msg = fmt::format("read get target failed, req {}, error {}", it->readIO(), targetResult.error());
      XLOG(ERR, msg);
      prepareTargetRecordGuard.reportWithCode(targetResult.error().code());
      co_return makeError(std::move(targetResult.error()));
    }
    auto target = std::move(*targetResult);
    if (!target->upToDate() && !BITFLAGS_CONTAIN(featureFlags, FeatureFlags::IGNORE_TARGET_STATE)) {
      auto msg = fmt::format("read target is not upToDate, req {}, target {}", it->readIO(), *target);
      XLOG(ERR, msg);
      prepareTargetRecordGuard.reportWithCode(StorageCode::kTargetStateInvalid);
      co_return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
    }
    it->state().storageTarget = target->storageTarget.get();
    if (FAULT_INJECTION_POINT(
            debugFlags.injectServerError(),
            true,
            UNLIKELY(it->readIO().rdmabuf.valid() && it->readIO().length > it->readIO().rdmabuf.size()))) {
      auto msg = fmt::format("invalid read buffer size {}", it->readIO());
      XLOG(ERR, msg);
      prepareTargetRecordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, std::move(msg));
    }
    auto [iter, inserted] = chainReadJobIndex.try_emplace(target, chainReadJobs.size());
    if (inserted) {
      chainReadJobs.emplace_back();
    }
    chainReadJobs[iter->second].push_back(&*it);
  }
  prepareTargetRecordGuard.report(true);

  // 2. prepare read jobs.
  auto prepareMetaRecordGuard = storageReadPrepareMeta.record();
  auto prepareBatchSize = config_.batch_read_prepare_batch_size();
  auto numTasks = (chainReadJobs.size() + prepareBatchSize - 1) / prepareBatchSize;

  if (numTasks <= 1) {
    for (auto &jobs : chainReadJobs) {
      auto *storageTarget = jobs.front()->state().storageTarget;
      storageTarget->aioPrepareBatchRead(jobs, readUncommitted, updateAccessTsPrimary, updateAccessTsSecondary);
    }
  } else {
    const folly::Executor::KeepAlive<> executor = co_await folly::coro::co_current_executor;
    folly::coro::Baton baton{};
    std::atomic<uint32_t> remaining{static_cast<uint32_t>(numTasks)};

    for (size_t i = 0; i < numTasks; ++i) {
      auto start = i * prepareBatchSize;
      auto count = std::min(size_t{prepareBatchSize}, chainReadJobs.size() - start);
      auto batch = std::span<std::vector<AioReadJob *>>(chainReadJobs.data() + start, count);
      executor->add([batch, readUncommitted, updateAccessTsPrimary, updateAccessTsSecondary, &remaining, &baton] {
        for (auto &jobs : batch) {
          auto *storageTarget = jobs.front()->state().storageTarget;
          storageTarget->aioPrepareBatchRead(jobs, readUncommitted, updateAccessTsPrimary, updateAccessTsSecondary);
        }
        if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
          baton.post();
        }
      });
    }

    co_await baton;
  }
  prepareMetaRecordGuard.report(true);

  // 2.5. Hot chunk cache and top-k statistics. Inline chunks and cache hits are
  // already in memory, so only other reads contribute to the top-k statistics.
  auto &hotChunkCache = components_.hotChunkCache;
  bool hasCachedReads = false;
  uint64_t cachedAlignedBytes = 0;
  std::vector<std::pair<AioReadJob *, folly::fbstring>> populateJobs;
  SCOPE_EXIT {
    for (const auto &[job, key] : populateJobs) {
      hotChunkCache.finishPopulate(key);
    }
  };
  {
    const bool cacheEnabled = !bypassDiskIO && hotChunkCache.enabled();
    const bool canPopulateCache = req.userInfo.uid >= flat::Uid{10};
    const double admissionReadRatio = hotChunkCache.config().admission_read_ratio();
    const uint64_t admissionReadCount = hotChunkCache.config().admission_read_count();
    const uint64_t maxCachedChunkSize = std::min<uint64_t>(hotChunkCache.config().max_chunk_size(), 64_MB);
    for (AioReadJobIterator it(&batch); it; it++) {
      auto &job = *it;
      if (job.inlineData()) {
        continue;
      }
      auto &state = job.state();
      const auto &key = job.readIO().key;
      if (const auto *chunk = state.chunkHolder.ownedReadChunk();
          cacheEnabled && !state.preparedResult.hasError() && chunk) {
        auto cacheKey = HotChunkCache::makeKey(key.vChainId.chainId, key.chunkId);
        if (auto entry = hotChunkCache.lookup(cacheKey, *chunk); entry && entry->data.size() == state.chunkLen) {
          state.cacheEntry = std::move(entry);
          hasCachedReads = true;
          cachedAlignedBytes += job.alignedLength();
          continue;  // cached chunks are excluded from the top-k statistics.
        }
        components_.topChunks.add(key.vChainId.chainId, key.chunkId);
        if (canPopulateCache && state.dataLength > 0 && state.chunkLen <= maxCachedChunkSize &&
            (admissionReadRatio > 0.0
                 ? static_cast<double>(state.dataLength) / state.chunkLen >= admissionReadRatio
                 : components_.topChunks.count(key.vChainId.chainId, key.chunkId) >= admissionReadCount) &&
            hotChunkCache.tryBeginPopulate(cacheKey, state.chunkLen)) {
          job.expandForCachePopulate();
          populateJobs.emplace_back(&job, std::move(cacheKey));
        }
      } else {
        components_.topChunks.add(key.vChainId.chainId, key.chunkId);
      }
    }
  }
  const bool serveCacheHitsOnReadPool = hasCachedReads && cachedAlignedBytes <= kReadPoolCacheBytes;

  // NIC-level read bandwidth limiting. Charge reads transmitted through either legacy
  // RDMA write or RDMA pull. Reads with neither an rdmabuf nor the pull flag are returned
  // inline through allocatedBuf and must not be throttled here. Run
  // this after metadata preparation (so invalid/missing chunks do not consume tokens and
  // actual dataLength is known) but before RDMA buffer allocation and disk IO.
  if (!bypassRdmaXmit) {
    uint64_t rdmaWriteBytes = 0;
    for (AioReadJobIterator it(&batch); it; it++) {
      auto &job = *it;
      if (!job.state().preparedResult.hasError() && (job.readIO().useRDMAPull() || job.readIO().rdmabuf.valid())) {
        rdmaWriteBytes += job.state().dataLength;
      }
    }
    if (rdmaWriteBytes != 0) {
      if (auto ratio = config_.max_rdma_read_bandwidth_ratio(); ratio > 0.0) {
        auto *ibSocket = ctx.transport()->ibSocket();
        if (ibSocket != nullptr) {
          auto deviceId = ibSocket->device()->id();
          auto burstSeconds = config_.max_rdma_read_bandwidth_burst_seconds();
          if (!nicReadBandwidthLimiter_.tryAcquire(deviceId, rdmaWriteBytes, ratio, burstSeconds)) {
            auto ibdevTagSet = monitor::instanceTagSet(ibSocket->device()->name());
            storageReadNicThrottledCount.addSample(1, ibdevTagSet);
            auto msg = fmt::format("Refuse batch read, NIC {} read bandwidth exceeds {:.2f} of line rate",
                                   ibSocket->device()->name(),
                                   ratio);
            XLOG(WARN, msg);
            co_return makeError(StorageClientCode::kBandwidthThrottled, std::move(msg));
          }
        }
      }
    }
  }

  // 2.7. user QoS admission (see UserQosLimiter). Charge per-disk {bytes, IOPS} budgets
  // with the actual disk IO of this batch: jobs that failed preparation, are served from
  // the hot chunk cache, or carry inline data never touch the disk and are excluded. Runs
  // after metadata preparation, before allocating buffers. Low-priority fair dispatch
  // and its shared rate reservation wait until the buffers are ready.
  PendingFairDispatch pendingDispatch;
  if (!bypassDiskIO) {
    auto diskRates = userQosLimiter_.diskRatesSnapshot();
    if (UserQosLimiter::rateEnabled(UserQosLimiter::Op::kRead, diskRates)) {
      CO_RETURN_ON_ERROR(co_await admitReadBatch(batch, req.userInfo, &pendingDispatch, std::move(diskRates), &ctx));
    }
  }

  // 3. prepare buffer.
  if (bypassDiskIO && bypassRdmaXmit) {
    // No disk reading or network transmission is required, so there is no need to apply for buffers.
  } else {
    auto prepareBufferRecordGuard = storageReadPrepareBuffer.record();
    auto bufferSize = [bypassRdmaXmit](AioReadJob &job) -> uint32_t {
      if (!job.state().preparedResult) {
        return 0;
      }
      const bool rdma = job.readIO().useRDMAPull() || job.readIO().rdmabuf.valid();
      if (job.state().cacheEntry) {
        return rdma && !bypassRdmaXmit ? job.state().dataLength : 0;
      }
      return !rdma && job.inlineData() ? 0 : job.alignedLength();
    };
    BufferPool::PreAllocation preAllocation{};
    for (AioReadJobIterator it(&batch); it; it++) {
      preAllocation.add(bufferSize(*it));
    }
    if (preAllocation.bufCount16MiB || preAllocation.bufCount64MiB) {
      auto allocationResult = co_await components_.rdmabufPool.allocate(preAllocation.bufCount16MiB,
                                                                        preAllocation.bufCount64MiB,
                                                                        BufferPool::AllocationType::Normal);
      if (UNLIKELY(!allocationResult)) {
        prepareBufferRecordGuard.reportWithCode(allocationResult.error().code());
        CO_RETURN_AND_LOG_ON_ERROR(allocationResult);
      }
      allocation = std::move(*allocationResult);

      for (AioReadJobIterator it(&batch); it; it++) {
        auto &job = *it;
        const auto size = bufferSize(job);
        if (size == 0) {
          continue;
        }
        auto allocateResult = allocation.allocate(size);
        if (UNLIKELY(!allocateResult)) {
          auto msg = fmt::format("read allocate buffer failed, req {}, length {}", job.readIO(), size);
          XLOG(ERR, msg);
          prepareBufferRecordGuard.reportWithCode(RPCCode::kRDMANoBuf);
          co_return makeError(RPCCode::kRDMANoBuf, std::move(msg));
        }
        job.state().localbuf = std::move(*allocateResult);
      }
    }
    prepareBufferRecordGuard.report(true);
  }

  // Reads and writes both acquire buffers before disk slots.
  UserQosFairQueue::Permit dispatchPermit;
  if (!pendingDispatch.charges.empty()) {
    auto permit = co_await dispatchUserQos(UserQosLimiter::Op::kRead, req.userInfo, pendingDispatch, &ctx);
    CO_RETURN_ON_ERROR(permit);
    dispatchPermit = std::move(*permit);
  }

  if (bypassDiskIO) {
    // bypass disk io.
    for (AioReadJobIterator it(&batch); it; it++) {
      if (it->state().preparedResult.hasError()) {
        it->result().lengthInfo = makeError(it->state().preparedResult.error());
      } else {
        it->result().lengthInfo = it->readIO().length;
      }
      batch.finish(&*it);
    }
  } else {
    // 4. Start AIO jobs. Dispatch small cache reads on the read pool while disk I/O proceeds.
    auto recordGuard = storageAioEnqueueRecoder.record();
    const auto filter =
        serveCacheHitsOnReadPool ? AioReadJobIterator::Filter::Uncached : AioReadJobIterator::Filter::All;
    for (uint32_t start = 0; start < batch.size(); start += jobSplitSize) {
      AioReadJobIterator jobs(&batch, start, jobSplitSize, filter);
      if (jobs) {
        co_await components_.aioReadWorker.enqueue(jobs);
      }
    }
    recordGuard.report(true);
  }

  auto waitAioAndPostRecordGuard = storageWaitAioAndPostRecoder.record(tags);
  auto waitAioRecordGuard = storageWaitAioRecoder.record(tags);
  if (serveCacheHitsOnReadPool) {
    for (AioReadJobIterator it(&batch); it; it++) {
      if (it->state().cacheEntry) {
        it->setCachedResult();
      }
    }
  }
  co_await batch.complete();
  dispatchPermit = {};
  waitAioRecordGuard.report(true);

  std::set<Path> offlinePaths{};
  std::set<Path> checksumMismatchPaths{};
  std::set<Path> reportedReadFailurePaths{};
  std::set<Path> reportedRocksDBFailurePaths{};
  for (AioReadJobIterator it(&batch); it; it++) {
    const auto &lengthInfo = it->result().lengthInfo;
    if (lengthInfo.hasError() && it->state().storageTarget) {
      const auto &error = lengthInfo.error();
      auto *storageTarget = it->state().storageTarget;
      auto path = storageTarget->path().parent_path();
      if (error.code() == StorageCode::kChunkReadFailed && reportedReadFailurePaths.insert(path).second) {
        ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskReadFailure, "batch_read", [&](ImportantEvent &event) {
          event.addField("operation", "read")
              .addField("target_id", fmt::format("{}", storageTarget->targetId()))
              .addField("chain_id", it->readIO().key.vChainId.chainId.toUnderType())
              .addField("disk_index", storageTarget->diskIndex())
              .addField("disk_path", path.string())
              .addField("target_path", storageTarget->path().string())
              .addField("read_io", fmt::format("{}", it->readIO()))
              .addField("status_code", static_cast<int64_t>(error.code()))
              .addField("error", fmt::format("{}", error))
              .addMetricTag(monitor::TagKey::kTag, "read");
        });
      } else if (error.code() == StorageCode::kChunkMetadataGetError &&
                 reportedRocksDBFailurePaths.insert(path).second) {
        ImportantEvent::reportNoexcept(ImportantEvent::Type::RocksDBFailure, "batch_read", [&](ImportantEvent &event) {
          event.addField("operation", "metadata_read")
              .addField("target_id", fmt::format("{}", storageTarget->targetId()))
              .addField("chain_id", it->readIO().key.vChainId.chainId.toUnderType())
              .addField("disk_index", storageTarget->diskIndex())
              .addField("disk_path", path.string())
              .addField("target_path", storageTarget->path().string())
              .addField("read_io", fmt::format("{}", it->readIO()))
              .addField("status_code", static_cast<int64_t>(error.code()))
              .addField("error", fmt::format("{}", error))
              .addMetricTag(monitor::TagKey::kTag, "metadata_read");
        });
      }
      if (error.code() != StorageCode::kChunkReadFailed && error.code() != StorageCode::kChecksumMismatch) {
        continue;
      }
      if (error.code() == StorageCode::kChecksumMismatch) {
        checksumMismatchPaths.insert(path);
      }
      if (offlinePaths.insert(path).second) {
        XLOGF(CRITICAL, "offline disk {} because of read error: {}, {}", path, it->readIO(), lengthInfo);
      }
    }
  }
  for (const auto &path : offlinePaths) {
    components_.targetMap.offlineTargets(
        path,
        checksumMismatchPaths.contains(path) ? "read_checksum_mismatch" : "disk_error");
  }

  if (pullRequested) {
    batch.copyToAllocatedBuffers();

    auto *ibSocket = ctx.transport()->ibSocket();
    if (UNLIKELY(ibSocket == nullptr)) {
      waitAioAndPostRecordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "batchRead RDMA pull requires an RDMA transport");
    }

    std::vector<net::RDMABuf> sources;
    sources.reserve(batch.size());
    std::vector<net::RDMAPullDestinationSpan> destinations;
    destinations.reserve(batch.size());
    uint32_t destinationId = 0;
    uint64_t pullBytes = 0;
    for (AioReadJobIterator it(&batch); it; it++, ++destinationId) {
      auto &job = *it;
      if (!job.readIO().useRDMAPull() || !job.result().lengthInfo || *job.result().lengthInfo == 0) {
        continue;
      }
      const auto length = *job.result().lengthInfo;
      if (UNLIKELY(!job.state().localbuf.valid())) {
        waitAioAndPostRecordGuard.reportWithCode(StatusCode::kFoundBug);
        co_return makeError(StatusCode::kFoundBug, "batchRead RDMA pull source buffer is missing");
      }
      auto source = job.rdmaBuffer(length);
      if (sources.empty() || !sources.back().tryExtend(source)) {
        sources.push_back(std::move(source));
      }
      destinations.push_back({destinationId, 0, length});
      pullBytes += length;
    }
    if (hasCachedReads) {
      batch.releaseCacheEntries();
    }
    if (sources.empty()) {
      rsp.rdmaPull = net::RDMAPullResult{req.rdmaPull.transferId, 0, 0, 0};
    } else {
      auto rdmaSemaphoreIter = concurrentRdmaWriteSemaphore_.find(ibSocket->device()->id());
      if (rdmaSemaphoreIter == concurrentRdmaWriteSemaphore_.end()) {
        XLOGF(CRITICAL,
              "Cannot find RDMA operation semaphore for IB device #{} {}",
              ibSocket->device()->id(),
              ibSocket->device()->name());
        waitAioAndPostRecordGuard.reportWithCode(RPCCode::kIBDeviceNotFound);
        co_return makeError(RPCCode::kIBDeviceNotFound);
      }

      auto ibdevTagSet = monitor::instanceTagSet(ibSocket->device()->name());
      auto waitSemRecordGuard = storageWaitSemRecoder.record(ibdevTagSet);
      SemaphoreGuard guard(rdmaSemaphoreIter->second);
      co_await guard.coWait();

      if (UNLIKELY(ctx.isExpired())) {
        waitSemRecordGuard.reportWithCode(RPCCode::kRequestExpired);
        waitAioAndPostRecordGuard.reportWithCode(RPCCode::kRequestExpired);
        co_return makeError(RPCCode::kRequestExpired, "batch read request expired before RDMA pull");
      }
      waitSemRecordGuard.report(true);

      auto waitPostRecordGuard = storageWaitPostRecoder.record(
          monitor::instanceTagSet(fmt::format("{}-{}", req.userInfo.uid, ibSocket->device()->name())));
      auto pullResult =
          co_await components_.rdmaPullSender.sendBorrowedExplicit(ctx, req.rdmaPull, sources, destinations);
      if (pullResult) {
        rdmaWriteBytesRecorder.addSample(pullBytes);
        rdmaPullBytesRecorder.addSample(pullBytes);
        waitPostRecordGuard.succ();
      } else {
        waitPostRecordGuard.reportWithCode(pullResult.error().code());
        waitAioAndPostRecordGuard.reportWithCode(pullResult.error().code());
        co_return makeError(std::move(pullResult.error()));
      }
      rsp.rdmaPull = std::move(*pullResult);
    }
  }

  while (!pullRequested && !BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT)) {
    auto ibSocket = ctx.transport()->ibSocket();
    if (UNLIKELY(ibSocket == nullptr)) {
      XLOGF(ERR, "batch read no RDMA socket");
      waitAioAndPostRecordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "batch read no RDMA socket");
    }

    auto waitBatchRecordGuard = storageWaitBatchRecoder.record();
    auto writeBatch = ctx.writeTransmission();
    auto writeBytes = batch.addBufferToBatch(writeBatch);
    if (hasCachedReads) {
      batch.releaseCacheEntries();
    }
    waitBatchRecordGuard.report(true);

    if (writeBytes == 0) {
      break;
    }

    auto rdmaSemaphoreIter = concurrentRdmaWriteSemaphore_.find(ibSocket->device()->id());
    if (rdmaSemaphoreIter == concurrentRdmaWriteSemaphore_.end()) {
      XLOGF(CRITICAL,
            "Cannot find RDMA operation semaphore for IB device #{} {}",
            ibSocket->device()->id(),
            ibSocket->device()->name());
      waitAioAndPostRecordGuard.reportWithCode(RPCCode::kIBDeviceNotFound);
      co_return makeError(RPCCode::kIBDeviceNotFound);
    }

    auto ibdevTagSet = monitor::instanceTagSet(ibSocket->device()->name());
    auto transmissionReqTimeout = config_.rdma_transmission_req_timeout();
    if (ctx.packet().controlRDMA() && transmissionReqTimeout != 0_ms) {
      auto applyTransmissionRecordGuard = storageApplyTransmissionRecorder.record(ibdevTagSet);
      co_await writeBatch.applyTransmission(transmissionReqTimeout);
      applyTransmissionRecordGuard.succ();
    }

    auto waitSemRecordGuard = storageWaitSemRecoder.record(ibdevTagSet);
    SemaphoreGuard guard(rdmaSemaphoreIter->second);
    co_await guard.coWait();

    if (UNLIKELY(ctx.isExpired())) {
      waitSemRecordGuard.reportWithCode(RPCCode::kRequestExpired);
      waitAioAndPostRecordGuard.reportWithCode(RPCCode::kRequestExpired);
      co_return makeError(RPCCode::kRequestExpired, "batch read request expired before RDMA write");
    }
    waitSemRecordGuard.report(true);

    auto waitPostRecordGuard = storageWaitPostRecoder.record(
        monitor::instanceTagSet(fmt::format("{}-{}", req.userInfo.uid, ibSocket->device()->name())));

    // If the RDMA write does not complete within rdma_write_post_timeout, IBSocketManager's
    // periodic sweep forces the QP to ERROR and post() returns an error (see IBSocket).
    auto postResult = FAULT_INJECTION_POINT(debugFlags.injectServerError(),
                                            makeError(RPCCode::kRDMAPostFailed),
                                            (co_await writeBatch.post(config_.rdma_write_post_timeout())));

    if (UNLIKELY(!postResult)) {
      waitPostRecordGuard.reportWithCode(postResult.error().code());
      waitAioAndPostRecordGuard.reportWithCode(postResult.error().code());
      for (AioReadJobIterator it(&batch); it; it++) {
        it->result().lengthInfo = makeError(postResult.error());
      }
    } else {
      rdmaWriteBytesRecorder.addSample(writeBytes);
      waitPostRecordGuard.succ();
    }

    break;
  }
  waitAioAndPostRecordGuard.report(true);

  // 6. Cache the whole-chunk bytes verified by AioReadJob::setResult. The job
  // retains its strong read reference until it finishes.
  for (const auto &[job, key] : populateJobs) {
    auto &state = job->state();
    if (!state.cachePopulate || !job->result().lengthInfo || !state.localbuf.valid() ||
        !hotChunkCache.canStore(key, state.chunkLen)) {
      continue;
    }
    if (auto identity = state.chunkHolder.downgrade()) {
      auto entry = std::make_shared<HotChunkCacheEntry>(
          std::string(reinterpret_cast<const char *>(state.localbuf.ptr()), state.chunkLen),
          std::move(*identity));
      hotChunkCache.insert(key, std::move(entry));
    }
  }

  if (!BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_DISKIO)) {
    totalReadIOs_ += batch.size();
    storageReadCount.addSample(batch.size(), tags);
    storageReqReadSize.addSample(batch.size());
    auto totalReadBytes = 0ul;
    for (AioReadJobIterator it(&batch); it; it++) {
      if (it->result().lengthInfo) {
        totalReadBytes += *it->result().lengthInfo;
      }
    }
    totalReadBytes_ += totalReadBytes;
    storageReadBytes.addSample(totalReadBytes, tags);
    if (BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT)) {
      storageVerifyBytes.addSample(totalReadBytes);
    }
  }

  co_return rsp;
}

CoTryTask<WriteRsp> StorageOperator::write(ServiceRequestContext &requestCtx,
                                           const WriteReq &req,
                                           const net::TransportPtr &tr) {
  XLOGF(DBG1, "Received write request {} with tag {}", req, req.tag);

  WriteRsp rsp;
  rsp.tag = req.tag;
  auto tags = monitor::instanceTagSet(std::to_string(req.userInfo.uid));
  if (req.retryCount) {
    tags.addTag(monitor::TagKey::kTag, "retry");
  }

  // check whether the chain id in the payloads is consistent.
  LIST_FOREACH(payload, req.payload) {
    if (payload->key.vChainId != req.payload.key.vChainId) {
      auto msg = fmt::format("update request with differenct chain ids: {}", req);
      XLOG(ERR, msg);
      co_return makeError(StatusCode::kInvalidArg, std::move(msg));
    }
  }

  // resolve the target before the write semaphore: the disk index is needed by the user
  // per-uid rate check below. handleUpdate rechecks the head after acquiring the chunk locks.
  auto targetResult = FAULT_INJECTION_POINT(requestCtx.debugFlags.injectServerError(),
                                            makeError(StorageCode::kChainVersionMismatch),
                                            getHeadForWrite(req.payload.key.vChainId));
  if (UNLIKELY(!targetResult)) {
    co_return makeError(std::move(targetResult.error()));
  }
  auto target = std::move(*targetResult);

  // Charge the head's disk before taking its write semaphore or chunk locks.
  PendingFairDispatch pendingDispatch;
  auto diskRates = userQosLimiter_.diskRatesSnapshot();
  const auto diskIndex = target->storageTarget->diskIndex();
  if (UserQosLimiter::rateEnabled(UserQosLimiter::Op::kWrite, diskIndex, diskRates)) {
    const auto charge = writeDiskCharge(req.payload, diskIndex);
    if (charge.ios != 0) {
      CO_RETURN_ON_ERROR(co_await userQosAdmission(
          UserQosLimiter::Op::kWrite,
          req.userInfo,
          {&charge, 1},
          BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_DISKIO) ? nullptr : &pendingDispatch,
          std::move(diskRates),
          requestCtx.callContext));
    }
  }

  SemaphoreGuard writeGuard(writeSemaphore_);
  if (UNLIKELY(!writeGuard.tryWait())) {
    auto msg = fmt::format("Refuse write request, too many concurrent writes: {}", config_.write_max_concurrency());
    XLOG(WARN, msg);
    co_return makeError(RPCCode::kRequestRefused, std::move(msg));
  }

  UpdateReq updateReq{req.payload, {}, req.tag, req.retryCount, req.userInfo, req.featureFlags};
  updateReq.options.fromClient = true;
  applyHeadDeduplicationPolicy(updateReq, *target);

  WriteAdmissionContext writeAdmission{.clientDispatch = &pendingDispatch};
  rsp.result = co_await components_.reliableUpdate.update(requestCtx, updateReq, tr, target, {}, &writeAdmission);
  if (writeAdmission.rejected) {
    co_return makeError(std::move(rsp.result.lengthInfo.error()));
  }

  int64_t writeCount = 0;
  LIST_FOREACH_ZIP(result, rsp.result, payload, updateReq.payload) {
    if (LIKELY(bool(result->lengthInfo))) {
      XLOGF_IF(DFATAL,
               *result->lengthInfo != payload->length && !payload->isExtend(),
               "Length info in response {} not equal to write size in request {}, result: {}, write io: {}",
               *result->lengthInfo,
               payload->length,
               *result,
               *payload);
      storageWriteBytes.addSample(*result->lengthInfo, tags);
      storageTotalWriteBytes.addSample(*result->lengthInfo, target->storageTarget->targetTag());
      writeCount += payload->isWrite();
    }
  }
  if (writeCount != 0) {
    storageWriteCount.addSample(writeCount, tags);
  }

  XLOGF(DBG1, "Processed write request {} with tag {}, result: {}", updateReq, req.tag, rsp.result);
  co_return rsp;
}

void StorageOperator::applyHeadDeduplicationPolicy(UpdateReq &req, const Target &target) const {
  if (target.isHead &&
      (config_.skip_deduplication() || BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::SKIP_DEDUPLICATION))) {
    req.options.skipDeduplication = true;
  }
}

CoTryTask<UpdateRsp> StorageOperator::update(ServiceRequestContext &requestCtx,
                                             const UpdateReq &updateReq,
                                             const net::TransportPtr &tr) {
  auto req = updateReq;
  if (req.options.fromResyncWorker) {
    // Older workers send the resync marker with the default UID.
    req.userInfo.uid = kResyncWorkerUid;
  }
  XLOGF(DBG1, "Received update request {} with tag {}", req, req.tag);
  auto tags = monitor::instanceTagSet(std::to_string(req.userInfo.uid));
  if (req.retryCount) {
    tags.addTag(monitor::TagKey::kTag, "retry");
  }

  // check whether the chain id in the payloads is consistent.
  LIST_FOREACH(payload, req.payload) {
    if (payload->key.vChainId != req.payload.key.vChainId) {
      auto msg = fmt::format("update request with differenct chain ids: {}", req);
      XLOG(ERR, msg);
      co_return makeError(StatusCode::kInvalidArg, std::move(msg));
    }
  }

  UpdateRsp rsp;
  rsp.tag = req.tag;

  // get target for update from predecessor server.
  auto targetResult = FAULT_INJECTION_POINT(requestCtx.debugFlags.injectServerError(),
                                            makeError(StorageCode::kChainVersionMismatch),
                                            getTargetForUpdate(requestCtx, req));
  if (UNLIKELY(!targetResult)) {
    co_return makeError(std::move(targetResult.error()));
  }
  auto target = std::move(*targetResult);
  applyHeadDeduplicationPolicy(req, *target);

  WriteAdmissionContext writeAdmission;
  if (req.payload.updateType == UpdateType::REMOVE && req.tag.channel.id == ChannelId{0}) {
    rsp.result = co_await handleUpdate(requestCtx, req, tr, target, {}, &writeAdmission);
  } else {
    rsp.result = co_await components_.reliableUpdate.update(requestCtx, req, tr, target, {}, &writeAdmission);
  }

  if (auto *error = findBatchError(rsp.result); UNLIKELY(error != nullptr)) {
    XLOGF_IF(ERR,
             !req.options.fromResyncWorker || error->code() != StorageClientCode::kBandwidthThrottled,
             "Update request failed, req {}, error {}",
             req,
             *error);
    co_return makeError(*error);
  }

  auto &targetTag =
      req.options.isSyncing ? target->storageTarget->syncingTargetTag() : target->storageTarget->targetTag();
  int64_t writeCount = 0;
  LIST_FOREACH_ZIP(result, rsp.result, payload, req.payload) {
    if (LIKELY(bool(result->lengthInfo))) {
      storageUpdateBytes.addSample(*result->lengthInfo, tags);
      storageTotalWriteBytes.addSample(*result->lengthInfo, targetTag);
      writeCount += payload->isWrite();
    }
  }
  if (writeCount != 0) {
    storageUpdateWriteCount.addSample(writeCount, tags);
  }

  XLOGF(DBG1, "Processed update request {} with tag {}, result: {}", req, req.tag, rsp.result);

  co_return rsp;
}

static IOResult abortByBatch(IOResult results) {
  LIST_FOREACH(result, results) {
    if (result->lengthInfo.hasValue()) {
      result->lengthInfo = makeError(StorageCode::kAbortedByBatch);
    }
  }
  return results;
}

// Returns a chained batch response with same length if the chained batch request succeeds;
// otherwise returns an error result with length 1.
CoTask<IOResult> StorageOperator::handleUpdate(ServiceRequestContext &requestCtx,
                                               UpdateReq &req,
                                               const net::TransportPtr &tr,
                                               TargetPtr &target,
                                               std::span<const SourceChunk> sourceChunks,
                                               WriteAdmissionContext *writeAdmission) {
  auto recordGuard = storageHandleUpdateRecorder.record();

  // 1. get target.
  if (UNLIKELY(req.options.fromClient && !target->isHead)) {
    XLOGF(ERR, "non-head node receive a client update request");
    recordGuard.reportWithCode(StorageClientCode::kRoutingError);
    co_return list_make_error(
        req.payload,
        makeError(StorageClientCode::kRoutingError, "non-head node receive a client update request"));
  }
  if (UNLIKELY(req.options.fromClient && config_.read_only())) {
    auto msg = fmt::format("storage is readonly!");
    XLOG(ERR, msg);
    recordGuard.reportWithCode(StatusCode::kReadOnlyMode);
    co_return list_make_error(req.payload, makeError(StatusCode::kReadOnlyMode, std::move(msg)));
  }
  std::map<ChunkId, bool> chunkIds;
  LIST_FOREACH(payload, req.payload) {
    if (!payload->isWriteTruncateExtend() && !payload->isRemove() && !payload->isReadLock()) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return list_make_error(req.payload, makeError(StatusCode::kInvalidArg, "invalid update type"));
    }
    if (payload->isReadLock()) {
      auto validation = validateReadLockParameters(*payload);
      if (!validation) {
        recordGuard.reportWithCode(validation.error().code());
        co_return list_make_error(req.payload, makeError(std::move(validation.error())));
      }
    }
    if (UNLIKELY(payload->key.chunkId.data().empty())) {
      auto msg = fmt::format("update request with empty chunk id: {}", req);
      XLOG(ERR, msg);
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return list_make_error(req.payload, makeError(StatusCode::kInvalidArg, std::move(msg)));
    }
    auto [_, ok] = chunkIds.emplace(payload->key.chunkId, payload->isReadLock());
    if (!ok) {
      auto msg = fmt::format("update request with duplicate chunk id: {}", req);
      XLOG(ERR, msg);
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return list_make_error(req.payload, makeError(StatusCode::kInvalidArg, std::move(msg)));
    }
    if (req.options.isSyncing && (payload->isTruncate() || payload->isExtend())) {
      auto msg = fmt::format("reject truncate/extend request from syncing client: {}", req);
      XLOG(ERR, msg);
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return list_make_error(req.payload, makeError(StatusCode::kInvalidArg, std::move(msg)));
    }
  }

  if (req.options.fromClient && config_.reject_non_blob_client()) {
    LIST_FOREACH(payload, req.payload) {
      if (!(payload->flags & UpdateFlags::FromBlobClient)) {
        auto msg = fmt::format("reject update request from non-blob client: {}", req);
        XLOG(ERR, msg);
        recordGuard.reportWithCode(StatusCode::kInvalidArg);
        co_return list_make_error(req.payload, makeError(StatusCode::kInvalidArg, std::move(msg)));
      }
    }
  }

  XLOGF(DBG1, "Start the replication process, req: {}, tag: {}", req, req.tag);

  auto *clientDispatch = writeAdmission ? writeAdmission->clientDispatch : nullptr;
  const bool replicaWrite = writeAdmission && !clientDispatch;
  if (replicaWrite && req.options.fromResyncWorker) {
    const auto diskIndex = target->storageTarget->diskIndex();
    const auto charge = writeDiskCharge(req.payload, diskIndex);
    if (charge.ios != 0) {
      auto diskRates = userQosLimiter_.diskRatesSnapshot();
      if (UserQosLimiter::rateEnabled(UserQosLimiter::Op::kWrite, diskIndex, diskRates)) {
        auto rate = co_await userQosAdmission(UserQosLimiter::Op::kWrite,
                                              req.userInfo,
                                              {&charge, 1},
                                              nullptr,
                                              std::move(diskRates),
                                              requestCtx.callContext);
        if (!rate) {
          writeAdmission->rejected = true;
          recordGuard.reportWithCode(rate.error().code());
          co_return list_make_error(req.payload, makeError(std::move(rate.error())));
        }
      }
    }
  }

  // Keep completed trace snapshots alive until after chunk locks are released:
  // their shared_ptr deleters synchronously append to the trace log.
  std::shared_ptr<StorageEventTrace> headTrace;
  SCOPE_EXIT { recordUpdateCleanup(headTrace, traceReleaseTag); };
  StorageEventTrace *traceTail = nullptr;

  // 2. lock chunk.
  std::pair<std::unique_ptr<folly::coro::Baton[]>, std::vector<CoLockManager<>::Guard>> chunkLocks;
  // Release the guards while the batons in chunkLocks.first are still alive.
  SCOPE_EXIT { recordUpdateCleanup(chunkLocks.second, chunkUnlockTag); };

  // Preparing a new version replaces a pending one, which the successor may have committed. Settle that one first.
  const bool resolvePending = req.options.fromClient && !req.options.isSyncing &&
                              !BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_DISKIO);
  // Every chunk can have a pending update of its own, and other writers can change them in between.
  const size_t maxAttempts = 2 * chunkIds.size() + 2;
  bool mayBeCommitted = false;
  for (size_t attempt = 0;; ++attempt) {
    auto lockRecordGuard = waitChunkLockRecorder.record();
    chunkLocks = co_await target->storageTarget->lockChunks(chunkIds, fmt::to_string(req.tag));
    lockRecordGuard.report(true);

    // A client write may follow the current version while the same local head owns the locked chunks.
    const auto requested = req.payload.key.vChainId;
    auto targetResult =
        clientDispatch ? getHeadForWrite(requested, target.get()) : components_.targetMap.getByChainId(requested);
    if (UNLIKELY(!targetResult)) {
      recordGuard.reportWithCode(targetResult.error().code());
      co_return list_make_error(req.payload, makeError(std::move(targetResult.error())));
    }
    if ((*targetResult)->storageTarget != target->storageTarget) {
      recordGuard.reportWithCode(StorageClientCode::kRoutingError);
      co_return list_make_error(
          req.payload,
          makeError(StorageClientCode::kRoutingError, "local storage target changed while locking chunks"));
    }
    {
      auto guard = storageUpdateCleanupRecorder.record(targetReplaceTag);
      target = std::move(*targetResult);
      guard.succ();
    }
    if (UNLIKELY(target->vChainId != requested)) {
      LIST_FOREACH(payload, req.payload) { payload->key.vChainId = target->vChainId; }
    }

    if (resolvePending) {
      if (auto result = findResolvedUpdate(requestCtx.tag, req, *target)) {
        recordGuard.succ();
        co_return std::move(*result);
      }
    }
    const ChunkId *pending = nullptr;
    for (const auto &[chunkId, _] : chunkIds) {
      auto request = target->storageTarget->pendingRequest(chunkId);
      if (LIKELY(!request.has_value())) {
        continue;
      }
      // An earlier attempt may have reached the rest of the chain.
      mayBeCommitted = true;
      // A retry prepares the same version with the same content again.
      if (request->clientId != requestCtx.tag.clientId || request->requestId != requestCtx.tag.requestId) {
        pending = &chunkId;
        break;
      }
    }
    if (LIKELY(pending == nullptr) || !resolvePending) {
      break;
    }
    mayBeCommitted = false;

    // The batch of the pending update can include chunks that are not locked here.
    recordUpdateCleanup(chunkLocks.second, chunkUnlockTag);
    if (UNLIKELY(attempt >= maxAttempts)) {
      recordGuard.reportWithCode(StorageClientCode::kResourceBusy);
      co_return list_make_error(req.payload,
                                makeError(StorageClientCode::kResourceBusy, "too many pending updates to resolve"));
    }
    auto resolveResult = co_await resolvePendingUpdate(requestCtx, target, *pending);
    if (UNLIKELY(!resolveResult)) {
      recordGuard.reportWithCode(resolveResult.error().code());
      co_return list_make_error(req.payload, makeError(std::move(resolveResult.error())));
    }
  }

  IOResult updateResultHead;
  IOResult *updateResultTail = nullptr;
  CommitContext commitCtxHead;
  SCOPE_EXIT { recordUpdateCleanup(commitCtxHead, commitContextsCleanupTag); };
  CommitContext *commitCtxTail = nullptr;

  const auto &appInfo = components_.getAppInfo();

  // 3. update local target.
  auto prepareBufferRecordGuard = storageWritePrepareBufferRecorder.record();
  BufferPool::PreAllocation preAllocation{};
  LIST_FOREACH(payload, req.payload) {
    if (payload->inlinebuf.data.empty() && payload->length != 0 && payload->isWrite()) {
      preAllocation.add(payload->length);
    }
  }
  auto allocationType =
      req.options.fromClient ? BufferPool::AllocationType::Normal : BufferPool::AllocationType::Update;
  auto allocationResult = co_await components_.rdmabufPool.allocate(preAllocation.bufCount16MiB,
                                                                    preAllocation.bufCount64MiB,
                                                                    allocationType);
  if (UNLIKELY(allocationResult.hasError())) {
    prepareBufferRecordGuard.reportWithCode(allocationResult.error().code());
    recordGuard.reportWithCode(allocationResult.error().code());
    co_return list_make_error(req.payload, makeError(std::move(allocationResult.error())));
  }
  auto allocation = std::move(*allocationResult);
  SCOPE_EXIT { recordUpdateCleanup(allocation, bufferReleaseTag); };

  // 3. update local target.
  // Phase A (sequential): allocate RDMA buffers and build per-op contexts.
  // Phase B (sequential): batch all RDMA reads into a single ibSocket post.
  // Phase C (concurrent): run doUpdate for all ops concurrently; RDMA data is already ready.

  // Per-op context prepared sequentially, consumed concurrently during doUpdate, then
  // results are processed sequentially afterwards.
  struct PerOpContext {
    UpdateIO *payload;
    UpdateIO currentPayload;
    CommitContext commitCtx;
    std::shared_ptr<StorageEventTrace> trace;
    IOResult updateResult;
    net::RDMABuf rdmaBuf;  // pre-allocated; moved into doUpdate
    bool needsRdmaRead{};  // true when data must be fetched via RDMA from the client
  };

  auto numOps = chunkIds.size();
  std::vector<PerOpContext> opCtxs;
  SCOPE_EXIT { recordUpdateCleanup(opCtxs, opContextsCleanupTag); };
  opCtxs.reserve(numOps);

  // Phase A: build per-op contexts and pre-allocate RDMA buffers sequentially.
  // Buffer allocation uses a shared stateful Allocation object and must be serial.
  LIST_FOREACH(payload, req.payload) {
    auto &ctx = opCtxs.emplace_back();
    ctx.payload = payload;
    ctx.commitCtx.commitIO.key = payload->key;
    ctx.commitCtx.commitIO.isRemove = payload->isRemove();
    ctx.commitCtx.isReadLock = payload->isReadLock();

    if (payload->inlinebuf.data.empty() && payload->length != 0 && payload->isWrite()) {
      auto buf = allocation.allocate(payload->length);
      if (UNLIKELY(!buf)) {
        prepareBufferRecordGuard.reportWithCode(RPCCode::kRDMANoBuf);
        recordGuard.reportWithCode(RPCCode::kRDMANoBuf);
        co_return list_make_error(
            req.payload,
            makeError(RPCCode::kRDMANoBuf,
                      fmt::format("write allocate buffer failed, error {}, length {}", buf.error(), payload->length)));
      }
      ctx.rdmaBuf = std::move(*buf);
      // sourceChunks path does not use ibSocket for RDMA; only the plain client-RDMA path does.
      ctx.needsRdmaRead = sourceChunks.empty() && !BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT);
    }

    copyExceptNext(ctx.currentPayload, *payload);
    ctx.trace = storageEventTrace_.newEntry(StorageEventTrace{
        .clusterId = appInfo.clusterId,
        .nodeId = appInfo.nodeId,
        .targetId = target->targetId,
        .updateReq =
            UpdateReq{
                .payload = ctx.currentPayload,
                .options = req.options,
                .tag = req.tag,
                .retryCount = req.retryCount,
                .userInfo = req.userInfo,
                .featureFlags = req.featureFlags,
                .debugFlags = req.debugFlags,
            },
    });

    // Retain each entry immediately, including when a later op fails Phase A.
    if (traceTail) {
      traceTail->next = ctx.trace;
    } else {
      headTrace = ctx.trace;
    }
    traceTail = ctx.trace.get();
  }
  prepareBufferRecordGuard.report(true);

  // Phase B: issue a single batched RDMA read for all ops that need client data.
  // Batching reduces the number of RDMA round-trips from N to 1.
  bool rdmaDataReady = false;
  if (auto ibSocket = tr ? tr->ibSocket() : nullptr) {
    auto readBatch = ibSocket->rdmaReadBatch();
    readBatch.reserve(numOps, numOps);
    size_t rdmaBatchSize = 0;
    for (auto &ctx : opCtxs) {
      if (!ctx.needsRdmaRead) {
        continue;
      }
      // Use the span overload to borrow ctx.rdmaBuf without consuming it;
      // ownership is transferred to doUpdate in Phase C.
      auto batchAddResult = readBatch.add(ctx.payload->rdmabuf, std::span(&ctx.rdmaBuf, 1));
      if (UNLIKELY(!batchAddResult)) {
        XLOGF(ERR, "batch write add to batch failed, req {}, error {}", ctx.currentPayload, batchAddResult.error());
        recordGuard.reportWithCode(batchAddResult.error().code());
        co_return list_make_error(req.payload, makeError(batchAddResult.error()));
      }
      ++rdmaBatchSize;
    }

    if (rdmaBatchSize > 0) {
      auto rdmaSemaphoreIter = concurrentRdmaReadSemaphore_.find(ibSocket->device()->id());
      if (rdmaSemaphoreIter == concurrentRdmaReadSemaphore_.end()) {
        auto msg = fmt::format("Cannot find RDMA operation semaphore for IB device #{} {}",
                               ibSocket->device()->id(),
                               ibSocket->device()->name());
        XLOG(CRITICAL, msg);
        recordGuard.reportWithCode(RPCCode::kIBDeviceNotFound);
        co_return list_make_error(req.payload, makeError(RPCCode::kIBDeviceNotFound, std::move(msg)));
      }

      auto ibdevTagSet = monitor::instanceTagSet(ibSocket->device()->name());
      auto waitSemRecordGuard = storageWriteWaitSemRecoder.record(ibdevTagSet);
      SemaphoreGuard guard(rdmaSemaphoreIter->second);
      co_await guard.coWait();

      if (UNLIKELY(requestCtx.callContext && requestCtx.callContext->isExpired())) {
        waitSemRecordGuard.reportWithCode(RPCCode::kRequestExpired);
        recordGuard.reportWithCode(RPCCode::kRequestExpired);
        co_return list_make_error(req.payload,
                                  makeError(RPCCode::kRequestExpired, "write request expired before RDMA read"));
      }
      waitSemRecordGuard.report(true);

      auto waitPostRecordGuard = storageWriteWaitPostRecoder.record(ibdevTagSet);

      // If the RDMA read does not complete within rdma_write_post_timeout, IBSocketManager's
      // periodic sweep forces the QP to ERROR and post() returns an error (see IBSocket).
      auto postResult = co_await readBatch.post(config_.rdma_write_post_timeout());
      if (UNLIKELY(!postResult)) {
        XLOGF(ERR, "batch write post RDMA failed, req {}, error {}", req, postResult.error());
        recordGuard.reportWithCode(postResult.error().code());
        waitPostRecordGuard.reportWithCode(postResult.error().code());
        co_return list_make_error(req.payload, makeError(std::move(postResult.error())));
      }
      waitPostRecordGuard.report(true);
      rdmaDataReady = true;
    }
  }

  if (BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER)) {
    auto checkGuard = storageWriteCheckBufferRecorder.record();
    auto *ctx = requestCtx.callContext;
    if (UNLIKELY(!ctx || !tr || ctx->isHttp() || ctx->transport() != tr)) {
      checkGuard.reportWithCode(StatusCode::kInvalidArg);
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return list_make_error(
          req.payload,
          makeError(StatusCode::kInvalidArg, "write request check requires the original binary RPC context"));
    }
    auto timeout = net::kClientRequestDefaultTimeout;
    if (auto remaining = ctx->remainingTime()) {
      timeout = std::min(timeout, *remaining);
    }
    if (UNLIKELY(timeout == Duration::zero())) {
      checkGuard.reportWithCode(RPCCode::kRequestExpired);
      recordGuard.reportWithCode(RPCCode::kRequestExpired);
      co_return list_make_error(req.payload,
                                makeError(RPCCode::kRequestExpired, "write request expired before sender check"));
    }

    // Hold every chunk lock while checking the original RPC, before updating any batch member.
    // Inline and metadata-only requests need this too: a timed-out forward must not replay after
    // a later request has changed the chunks. Once admitted, the locks prevent that later request
    // from overtaking us even if our sender subsequently times out.
    // For RDMA writes, all Reads must finish before this check. The peer may reuse its buffers
    // after replying: the bytes we already read remain valid.
    net::UserRequestOptions options;
    options.timeout = timeout;
    options.sendRetryTimes = 0;
    options.closeTransportOnTimeout = false;
    serde::Timestamp timestamp;
    serde::ClientContext reverseCtx(tr);
    auto status = co_await net::RequestStatus<>::query(reverseCtx, {ctx->packet().uuid}, &options, &timestamp);
    if (UNLIKELY(!status)) {
      checkGuard.reportWithCode(status.error().code());
      recordGuard.reportWithCode(status.error().code());
      co_return list_make_error(req.payload, makeError(std::move(status.error())));
    }
    if (UNLIKELY(!status->pending)) {
      checkGuard.reportWithCode(RPCCode::kRequestExpired);
      recordGuard.reportWithCode(RPCCode::kRequestExpired);
      co_return list_make_error(
          req.payload,
          makeError(RPCCode::kRequestExpired, "write sender is no longer waiting for this request"));
    }
    checkGuard.succ();
  }

  // Versions that may be committed later are kept, and the client must not take the last error as a definite rejection.
  auto unknownOutcome = [&](const Status &error) {
    recordGuard.reportWithCode(RPCCode::kTimeout);
    return list_make_error(
        req.payload,
        makeError(RPCCode::kTimeout, fmt::format("outcome is unknown after an earlier attempt, last error {}", error)));
  };

  auto guardFailed = [&](const Status &error) {
    if (mayBeCommitted && req.options.fromClient) {
      return unknownOutcome(error);
    }
    recordGuard.reportWithCode(error.code());
    return list_make_error(req.payload, makeError(error));
  };

  // Validate every read guard while holding all locks, before starting any batch update.
  // A forwarding hop retains the shared locks but omits the already checked conditions.
  for (auto &ctx : opCtxs) {
    const auto &payload = *ctx.payload;
    if (!payload.isReadLock() || (payload.expectedTag.empty() && payload.inlinebuf.data.empty())) {
      continue;
    }
    auto metadata = target->storageTarget->queryChunk(payload.key.chunkId);
    if (!metadata) {
      co_return guardFailed(metadata.error());
    }
    if (!payload.expectedTag.empty() && metadata->etag != payload.expectedTag) {
      co_return guardFailed(Status(StorageCode::kChunkETagMismatch, "read lock ETag does not match"));
    }
    if (!payload.inlinebuf.data.empty()) {
      if (metadata->inlineData.empty()) {
        co_return guardFailed(Status(
            StatusCode::kInvalidArg,
            fmt::format("READ_LOCK inlinebuf comparison for chunk {} requires an inline chunk", payload.key.chunkId)));
      }
      const std::string_view expectedData = payload.inlinebuf;
      if (metadata->size != expectedData.size() || std::string_view(metadata->inlineData) != expectedData) {
        co_return guardFailed(Status(StorageCode::kChunkDataMismatch,
                                     fmt::format("READ_LOCK inlinebuf does not match the entire contents of chunk {} "
                                                 "(expected length {}, actual length {})",
                                                 payload.key.chunkId,
                                                 expectedData.size(),
                                                 metadata->size)));
      }
    }
  }

  UserQosFairQueue::Permit dispatchPermit;
  if (clientDispatch && !clientDispatch->charges.empty()) {
    auto permit =
        co_await dispatchUserQos(UserQosLimiter::Op::kWrite, req.userInfo, *clientDispatch, requestCtx.callContext);
    if (!permit) {
      recordGuard.reportWithCode(permit.error().code());
      writeAdmission->rejected = true;
      co_return list_make_error(req.payload, makeError(std::move(permit.error())));
    }
    dispatchPermit = std::move(*permit);
  }

  // Foreground replication accounts for its local disk traffic without blocking on QoS.
  if (replicaWrite && !req.options.fromResyncWorker &&
      !BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::BYPASS_DISKIO)) {
    auto diskRates = userQosLimiter_.diskRatesSnapshot();
    const auto diskIndex = target->storageTarget->diskIndex();
    if (UserQosLimiter::rateEnabled(UserQosLimiter::Op::kWrite, diskIndex, diskRates)) {
      const auto charge = writeDiskCharge(req.payload, diskIndex);
      userQosLimiter_.accountForwardedWrite(config_.user_qos(), diskIndex, charge.bytes, charge.ios, diskRates);
    }
  }

  // Phase C: launch all doUpdate calls concurrently.  Each op owns its pre-allocated RDMABuf
  // (data already in place), so there is no shared mutable state between coroutines.
  {
    std::vector<folly::coro::Task<IOResult>> tasks;
    tasks.reserve(numOps);
    for (size_t i = 0; i < numOps; ++i) {
      auto &ctx = opCtxs[i];
      // Pass rdmaDataReady only for ops whose data was fetched in the batch above.
      tasks.push_back(doUpdate(requestCtx,
                               *ctx.payload,
                               ctx.commitCtx,
                               req.options,
                               req.featureFlags,
                               target->storageTarget,
                               tr,
                               std::move(ctx.rdmaBuf),
                               sourceChunks,
                               rdmaDataReady && ctx.needsRdmaRead));
    }
    auto results = co_await folly::coro::collectAllRange(std::move(tasks));
    for (size_t i = 0; i < numOps; ++i) {
      opCtxs[i].updateResult = std::move(results[i]);
      opCtxs[i].trace->updateRes = opCtxs[i].updateResult;
    }
  }

  // Process results sequentially: classify each op, build result and commitCtx linked lists.
  bool batchHasError = false;
  // Counters for detecting a fully-committed batch on retry.
  // - committedUpdateCount:      ops that returned kChunkCommittedUpdate (version already committed).
  // - committedDeleteSuccCount:  remove ops that succeeded with an empty dummy chunk (pos==0, no inline data),
  //                              indicating the chunk was already deleted or never existed.
  // - committedDeleteFailCount:  forwarded ETag-conditioned remove ops that got kChunkMetadataNotFound because
  //                              the chunk was already deleted by the previous successful execution.
  // If every op in the batch falls into one of these three categories, the batch was fully committed
  // in a prior attempt and we can return success immediately without re-running persist/forward/commit.
  auto committedUpdateCount = 0u;
  auto committedDeleteSuccCount = 0u;
  auto committedDeleteFailCount = 0u;
  auto readLockCount = 0u;
  uint64_t sweptIndexCount = 0;
  uint64_t sweptIndexBytes = 0;
  for (auto &ctx : opCtxs) {
    auto *payload = ctx.payload;
    auto &updateResult = ctx.updateResult;
    auto &commitCtx = ctx.commitCtx;
    auto &currentPayload = ctx.currentPayload;

    auto code = updateResult.lengthInfo ? StatusCode::kOK : updateResult.lengthInfo.error().code();
    if (code == StatusCode::kOK && payload->isReadLock()) {
      ++readLockCount;
      // Forwarding takes the batch's chain version from its first result, including
      // the fast return when the mutation entries were committed on a previous attempt.
      updateResult.commitChainVer = req.options.isSyncing ? req.options.commitChainVer : target->vChainId.chainVer;
    } else if (code == StatusCode::kOK) {
      // 1. write success.
      if (payload->updateVer == 0) {
        payload->updateVer = updateResult.updateVer;
      } else if (UNLIKELY(payload->updateVer != updateResult.updateVer)) {
        auto msg = fmt::format("write update version mismatch, req {}, result {}", currentPayload, updateResult);
        XLOG(DFATAL, msg);
        batchHasError = true;
        updateResult.lengthInfo = makeError(StorageCode::kChunkVersionMismatch, std::move(msg));
      }
      if (auto chunk = commitCtx.chunk.writing_chunk()) {
        if (payload->isRemove() && chunk->raw_meta().pos == 0 && chunk->raw_inline_data().empty()) {
          // Dummy deletion: removing a chunk that no longer exists (already committed
          // in a previous round).  Fix up commitVer to match updateVer so that the
          // fast-return path returns the same commitVer as the original execution.
          updateResult.commitVer = updateResult.updateVer;
          ++committedDeleteSuccCount;
        } else if (payload->isRemove() && req.options.fromClient && !req.options.isSyncing &&
                   payload->expectedTag.empty() && !payload->maxAccessTimestamp &&
                   isNamedBlobDirIndex(payload->key.chunkId.data())) {
          // Directory sweeps delete named indexes unconditionally. The engine's remove handle
          // retains the actual old payload under the chunk lock until commit consumes it.
          ++sweptIndexCount;
          auto bytes = chunk->raw_inline_data();
          if (!bytes.empty())
            sweptIndexBytes += sweptBlobLength({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
        }
      }
    } else if (code == StorageCode::kChunkMissingUpdate) {
      // 2. missing update.
      XLOGF(DFATAL, "write missing update and block, req {}, result {}", currentPayload, updateResult);
      batchHasError = true;
    } else if (code == StorageCode::kChunkCommittedUpdate) {
      // 3. committed update, considered as a successful write.
      ++committedUpdateCount;
      updateResult.lengthInfo = payload->length;
      updateResult.updateVer = payload->updateVer;
      updateResult.commitVer = payload->updateVer;
      XLOGF(WARN, "write committed update, req {}, result {}", currentPayload, updateResult);
    } else if (code == StorageCode::kChunkETagMismatch) {
      // 4. etag mismatch.
      XLOGF(WARN, "write etag mismatch, req {}, result {}", currentPayload, updateResult);
      batchHasError = true;
    } else if (code == StorageCode::kChunkMetadataNotFound) {
      // 5. chunk not found.
      XLOGF(DBG1, "update to nonexistent chunk, req {}, result {}", currentPayload, updateResult);
      if (!req.options.fromClient && payload->isRemove() && !payload->expectedTag.empty()) {
        // Forwarded ETag-conditioned remove on an already-deleted chunk.  The previous execution
        // successfully committed the deletion, so the chunk metadata no longer exists.  The ETag
        // check inside chunk engine sees a non-empty expectedTag against an absent chunk and
        // converts the ETagMismatch into kChunkMetadataNotFound.  This is an idempotent success.
        ++committedDeleteFailCount;
        updateResult.lengthInfo = payload->length;
        updateResult.updateVer = payload->updateVer;
        updateResult.commitVer = payload->updateVer;
      } else {
        batchHasError = true;
      }
    } else if (code == StorageCode::kChunkAlreadyExists) {
      // 6. chunk already exists: the expected losing outcome of a FailIfExists (create-if-absent)
      // update, so it must not be reported as a server fault.
      XLOGF(WARN, "write chunk already exists, req {}, result {}", currentPayload, updateResult);
      batchHasError = true;
    } else if (code == StorageCode::kChunkAccessTimestampMismatch) {
      // 7. access timestamp condition not met: a retryable CAS miss on maxAccessTimestamp.
      XLOGF(WARN, "write access timestamp mismatch, req {}, result {}", currentPayload, updateResult);
      batchHasError = true;
    } else {
      XLOGF(ERR, "write update failed, req {}, result {}", currentPayload, updateResult);
      batchHasError = true;
    }

    if (updateResult.lengthInfo.hasValue()) {
      if (payload->desiredTag.empty() && commitCtx.chunk.chunk()) {
        auto tag = commitCtx.chunk.chunk()->raw_etag();
        payload->desiredTag.assign(tag.begin(), tag.end());
      }
      commitCtx.commitIO.commitVer = updateResult.updateVer;
    }
    list_concat(updateResultHead, updateResultTail, std::move(updateResult));
    list_concat(commitCtxHead, commitCtxTail, std::move(commitCtx));
  }
  // Detect a fully-committed batch: every op returned a committed/idempotent result.
  // committedDeleteFailCount is included in the trigger condition because it is the only counter
  // that indicates a prior committed execution (committedDeleteSuccCount alone is ambiguous: a
  // remove on a non-existent chunk also produces a dummy deletion on the first attempt).
  if (committedUpdateCount + committedDeleteFailCount > 0) {
    if (committedUpdateCount + committedDeleteSuccCount + committedDeleteFailCount + readLockCount == chunkIds.size()) {
      recordGuard.succ();
      co_return updateResultHead;
    } else {
      XLOGF(DFATAL,
            "batch update with some committed updates, req {}, result {}, committed {} + {} + {}, read locks {} < {}",
            req,
            serde::toJsonString(updateResultHead),
            committedUpdateCount,
            committedDeleteSuccCount,
            committedDeleteFailCount,
            readLockCount,
            chunkIds.size());
      batchHasError = true;
    }
  }
  auto &updateResult = updateResultHead;
  if (UNLIKELY(batchHasError)) {
    auto aborted = abortByBatch(std::move(updateResult));
    if (const auto *error = findBatchError(aborted);
        mayBeCommitted && req.options.fromClient && ReliableForwarding::shouldDiscardWrites(error->code())) {
      co_return unknownOutcome(*error);
    }
    recordGuard.reportWithCode(findBatchError(aborted)->code());
    co_return aborted;
  }
  XLOGF(DBG1, "Updated local chunk, target: {}, req: {}, result: {}", target->targetId, req, updateResult);

  auto &commitCtx = commitCtxHead;
  {
    auto persistResult =
        co_await doPersist(requestCtx, commitCtx, req.options, req.featureFlags, target->storageTarget);
    if (UNLIKELY(persistResult.lengthInfo.hasError())) {
      XLOGF(ERR, "persist failed, req {}, result {}", req, persistResult);
      recordGuard.reportWithCode(persistResult.lengthInfo.error().code());
      co_return persistResult;
    }
  }

  // Replication retries and the final metadata commit must be able to proceed independently of disk admission.
  dispatchPermit = {};

  // 4. forward to successor.
  auto forwardResult = co_await components_.reliableForwarding.forwardWithRetry(requestCtx, req, target, commitCtx);
  XLOGF_IF(DFATAL,
           !list_all_same(forwardResult, [](auto &r) { return r.lengthInfo.hasError(); }),
           "forward results should be all success or all failure: {}",
           forwardResult);

  XLOGF(DBG1,
        "Forwarded update to successor {}, target: {}, req: {}, tag: {}, result: {}",
        (target->successor ? target->successor->targetInfo.targetId : TargetId{0}),
        target->targetId,
        req,
        req.tag,
        forwardResult);

  LIST_FOREACH_ZIP_3(currTrace, *headTrace, forward, forwardResult, commit, commitCtx) {
    copyExceptNext(currTrace->forwardRes, *forward);
    currTrace->commitIO = commit->commitIO;
  }

  LIST_FOREACH_ZIP_3(update, updateResult, forward, forwardResult, commit, commitCtx) {
    if (forward->lengthInfo) {
      if (commit->isReadLock) {
        // Shared guards do not have a replicated update version or checksum.
        continue;
      } else if (UNLIKELY(commit->commitIO.commitVer != update->updateVer)) {
        auto msg = fmt::format("commit version mismatch, req: {}, successor {} != local {}",
                               req,
                               commit->commitIO.commitVer,
                               update->updateVer);
        XLOG(DFATAL, msg);
        batchHasError = true;
        forward->lengthInfo = makeError(StorageCode::kChunkVersionMismatch, std::move(msg));
      } else if (commit->commitIO.isRemove &&
                 (forward->checksum.type == ChecksumType::NONE || update->checksum.type == ChecksumType::NONE ||
                  commit->commitIO.isSyncing)) {
        // The known issue is that during the delete operation, it is possible for one side to encounter a "chunk not
        // found" situation.
        XLOGF(DBG1,
              "Remove op local checksum {} not equal to checksum {} generated by successor, key: {}, syncing: {}",
              update->checksum,
              forward->checksum,
              commit->commitIO.key,
              commit->commitIO.isSyncing);
      } else if (forward->checksum != update->checksum) {
        auto msg = fmt::format("Local checksum {} not equal to checksum {} generated by successor, key: {}",
                               update->checksum,
                               forward->checksum,
                               commit->commitIO.key);
        if (!requestCtx.debugFlags.faultInjectionEnabled()) {
          const auto eventChainId = commit->commitIO.key.vChainId.chainId;
          const auto eventChunkId = commit->commitIO.key.chunkId;
          const auto expectedChecksum = update->checksum;
          const auto actualChecksum = forward->checksum;
          auto suppressFatalEvent = ImportantEvent::reportAndSuppressFatalNoexcept(
              ImportantEvent::Type::WriteChecksumMismatch,
              "replica_forward",
              [&](ImportantEvent &event) {
                event.addField("operation", "write_replication")
                    .addField("target_id", fmt::format("{}", target->targetId))
                    .addField("chain_id", eventChainId.toUnderType())
                    .addField("disk_index", target->diskIndex)
                    .addField("target_path", target->path.string())
                    .addField("chunk_id", fmt::format("{}", eventChunkId))
                    .addField("expected_checksum", fmt::format("{}", expectedChecksum))
                    .addField("actual_checksum", fmt::format("{}", actualChecksum))
                    .addMetricTag(monitor::TagKey::kTag, "write_replication");
              });
          XLOG(DFATAL, msg);
        }
        batchHasError = true;
        forward->lengthInfo = makeError(StorageClientCode::kChecksumMismatch, std::move(msg));
      }
    } else if (forward->lengthInfo.error().code() == StorageCode::kNoSuccessorTarget) {
      forward->lengthInfo = 0;
    } else {
      batchHasError = true;
    }
  }
  if (UNLIKELY(batchHasError)) {
    XLOGF(ERR, "forward failed, req {}, result {}", req, forwardResult);
    auto aborted = abortByBatch(std::move(forwardResult));
    const auto code = findBatchError(aborted)->code();
    const bool rejected = ReliableForwarding::shouldDiscardWrites(code);
    // A predecessor retries after an unknown outcome and then finds the version pending. It keeps its own version from
    // then on, so return the rejection itself to end its retries.
    if (rejected && (mayBeCommitted ? req.options.fromClient : commitCtx.mayBeCommitted)) {
      co_return unknownOutcome(*findBatchError(aborted));
    }
    if (rejected && !mayBeCommitted) {
      UpdateJob discard(requestCtx, commitCtx, req.options, target->storageTarget, UpdateJob::MetadataOp::Discard);
      co_await updateWorker_.enqueue(&discard);
      co_await discard.complete();
      if (const auto &result = discard.result().lengthInfo; UNLIKELY(!result)) {
        offlineDiskOnWriteError(target->storageTarget,
                                result.error(),
                                "discard",
                                UpdateChecksumMismatchSource::Unknown);
        recordGuard.reportWithCode(result.error().code());
        co_return list_make_error(req.payload, makeError(result.error()));
      }
    }
    recordGuard.reportWithCode(code);
    co_return aborted;
  }

  // 5. commit.
  auto commitResult = co_await doCommit(requestCtx, commitCtx, req.options, req.featureFlags, target->storageTarget);
  XLOGF_IF(DFATAL,
           !list_all_same(commitResult, [](auto &r) { return r.lengthInfo.hasError(); }),
           "commit results should be all success or all failure: {}",
           commitResult);

  // The engine commits this batch atomically.
  if (sweptIndexCount && commitResult.lengthInfo) {
    sweptBlobs.addSample(sweptIndexCount);
    sweptBlobBytes.addSample(sweptIndexBytes);
  }

  LIST_FOREACH_ZIP(commitItem, commitResult, updateItem, updateResult) {
    if (LIKELY(bool(commitItem->lengthInfo))) {
      // 1. commit success.
      commitItem->lengthInfo = updateItem->lengthInfo;
      commitItem->checksum = updateItem->checksum;
    } else {
      // 2. commit fail.
      batchHasError = true;
    }
  }
  if (batchHasError) {
    XLOGF(ERR, "write commit failed, req {}, result {}", req, commitResult);
    auto aborted = abortByBatch(std::move(commitResult));
    recordGuard.reportWithCode(findBatchError(aborted)->code());
    co_return aborted;
  }

  XLOGF(DBG1,
        "Committed local chunk, target: {}, req: {}, tag: {}, result: {}",
        target->targetId,
        req,
        req.tag,
        commitResult);
  LIST_FOREACH_ZIP(currTrace, *headTrace, commitItem, commitResult) {
    copyExceptNext(currTrace->commitRes, *commitItem);
  }

  recordGuard.succ();
  co_return commitResult;
}

CoTask<IOResult> StorageOperator::doUpdate(ServiceRequestContext &requestCtx,
                                           UpdateIO &updateIO,
                                           CommitContext &commitCtx,
                                           const UpdateOptions &updateOptions,
                                           uint32_t featureFlags,
                                           const std::shared_ptr<StorageTarget> &target,
                                           const net::TransportPtr &tr,
                                           net::RDMABuf rdmaBuf,
                                           std::span<const SourceChunk> sourceChunks,
                                           bool rdmaDataReady /* = false */) {
  auto recordGuard = storageDoUpdateRecoder.record();
  if (updateIO.isReadLock()) {
    recordGuard.succ();
    IOResult result;
    result.lengthInfo = 0;
    co_return result;
  }
  UpdateJob job(requestCtx, updateIO, commitCtx, updateOptions, target);

  if (!updateIO.inlinebuf.data.empty() || updateIO.length == 0) {
    if (updateIO.inlinebuf.data.size() != updateIO.length) {
      auto msg = fmt::format("[BUG] Inline buffer size {} not equal to update size {}, io: {}",
                             updateIO.inlinebuf.data.size(),
                             updateIO.length,
                             updateIO);
      XLOG(DFATAL, msg);
      recordGuard.reportWithCode(StorageClientCode::kFoundBug);
      co_return makeError(StorageClientCode::kFoundBug, std::move(msg));
    }
    job.state().data = updateIO.inlinebuf.data.data();
  } else if (updateIO.isWrite()) {
    auto ibSocket = tr ? tr->ibSocket() : nullptr;
    if (UNLIKELY(ibSocket == nullptr)) {
      auto msg = fmt::format("update no RDMA socket, io: {}", updateIO);
      XLOG(ERR, msg);
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, std::move(msg));
    }

    if (UNLIKELY(!rdmaBuf.valid())) {
      auto msg = fmt::format("write rdma buffer not valid, req {}", updateIO);
      XLOG(ERR, msg);
      recordGuard.reportWithCode(RPCCode::kRDMANoBuf);
      co_return makeError(RPCCode::kRDMANoBuf, std::move(msg));
    }
    job.state().data = rdmaBuf.ptr();
    commitCtx.remoteBuf = rdmaBuf.toRemoteBuf();

    if (!sourceChunks.empty()) {
      auto result = co_await components_.remoteReader.read(rdmaBuf, sourceChunks, requestCtx);
      if (!result) {
        XLOGF(ERR,
              "failed to read remote chunks, req {}, remote chunks [{}], error {}",
              updateIO,
              fmt::join(sourceChunks.begin(), sourceChunks.end(), ", "),
              result.error());
        recordGuard.reportWithCode(result.error().code());
        CO_RETURN_ERROR(result);
      }
      updateIO.checksum = *result;
      job.updateIO().checksum = *result;
    } else if (!rdmaDataReady && !BITFLAGS_CONTAIN(featureFlags, FeatureFlags::BYPASS_RDMAXMIT)) {
      // rdmaDataReady means the data was already fetched via a batched RDMA read before doUpdate.
      auto readBatch = ibSocket->rdmaReadBatch();
      auto batchAddResult = readBatch.add(updateIO.rdmabuf, std::move(rdmaBuf));
      if (UNLIKELY(!batchAddResult)) {
        XLOGF(ERR, "write add to batch failed, req {}, error {}", updateIO, batchAddResult.error());
        recordGuard.reportWithCode(batchAddResult.error().code());
        co_return makeError(batchAddResult.error());
      }

      auto rdmaSemaphoreIter = concurrentRdmaReadSemaphore_.find(ibSocket->device()->id());
      if (rdmaSemaphoreIter == concurrentRdmaReadSemaphore_.end()) {
        auto msg = fmt::format("Cannot find RDMA operation semaphore for IB device #{} {}",
                               ibSocket->device()->id(),
                               ibSocket->device()->name());
        XLOG(CRITICAL, msg);
        recordGuard.reportWithCode(RPCCode::kIBDeviceNotFound);
        co_return makeError(RPCCode::kIBDeviceNotFound, std::move(msg));
      }

      auto ibdevTagSet = monitor::instanceTagSet(ibSocket->device()->name());
      auto waitSemRecordGuard = storageWriteWaitSemRecoder.record(ibdevTagSet);
      SemaphoreGuard guard(rdmaSemaphoreIter->second);
      co_await guard.coWait();

      if (UNLIKELY(requestCtx.callContext && requestCtx.callContext->isExpired())) {
        waitSemRecordGuard.reportWithCode(RPCCode::kRequestExpired);
        recordGuard.reportWithCode(RPCCode::kRequestExpired);
        co_return makeError(RPCCode::kRequestExpired, "write request expired before RDMA read");
      }
      waitSemRecordGuard.report(true);

      auto waitPostRecordGuard = storageWriteWaitPostRecoder.record(ibdevTagSet);
      auto postResult = co_await readBatch.post();
      if (UNLIKELY(!postResult)) {
        XLOGF(ERR, "write post RDMA failed, req {}, error {}", updateIO, postResult.error());
        recordGuard.reportWithCode(postResult.error().code());
        waitPostRecordGuard.reportWithCode(postResult.error().code());
        co_return makeError(std::move(postResult.error()));
      } else {
        waitPostRecordGuard.report(true);
      }
    }
  }

  if (BITFLAGS_CONTAIN(featureFlags, FeatureFlags::BYPASS_DISKIO)) {
    job.setResult(updateIO.length);
  } else {
    co_await updateWorker_.enqueue(&job);
    co_await job.complete();
  }
  if (LIKELY(bool(job.result().lengthInfo))) {
    recordGuard.succ();
  } else {
    auto code = job.result().lengthInfo.error().code();
    recordGuard.reportWithCode(code);
    offlineDiskOnWriteError(target,
                            job.result().lengthInfo.error(),
                            "update",
                            requestCtx.debugFlags.faultInjectionEnabled() ? UpdateChecksumMismatchSource::Unknown
                                                                          : job.state().checksumMismatchSource);
  }
  // promptly drop any (now stale) hot chunk cache entry of this chunk. correctness does not
  // depend on this: cache lookups compare the raw chunk pointer, which changes on every update.
  {
    auto guard = storageUpdateCleanupRecorder.record(cacheInvalidateTag);
    components_.hotChunkCache.invalidate(HotChunkCache::makeKey(updateIO.key.vChainId.chainId, updateIO.key.chunkId));
    guard.succ();
  }
  co_return std::move(job.result());
}

static std::string resolvedUpdateKey(const MessageTag &tag, ChainId chainId) {
  return fmt::format("{}:{}:{}", tag.clientId, tag.requestId, chainId);
}

std::optional<IOResult> StorageOperator::findResolvedUpdate(const MessageTag &tag,
                                                            const UpdateReq &req,
                                                            const Target &target) {
  // The caller holds the chunk locks, and results are published under them.
  if (LIKELY(!hasResolvedUpdates_.load(std::memory_order_relaxed))) {
    return std::nullopt;
  }
  const auto key = resolvedUpdateKey(tag, target.vChainId.chainId);
  return resolvedUpdates_.withLock(
      [&](ResolvedUpdates &updates) -> std::optional<IOResult> {
        auto it = updates.find(key);
        if (it == updates.end()) {
          return std::nullopt;
        }
        IOResult head;
        IOResult *tail = nullptr;
        LIST_FOREACH(payload, req.payload) {
          IOResult result{};
          if (payload->isReadLock()) {
            result.lengthInfo = 0;
            result.commitChainVer = target.vChainId.chainVer;
          } else if (auto chunk = it->second.find(payload->key.chunkId); chunk != it->second.end()) {
            copyExceptNext(result, chunk->second);
            if (!payload->isTruncate() && !payload->isExtend()) {
              result.lengthInfo = payload->length;
            }
          } else {
            return std::nullopt;
          }
          list_concat(head, tail, std::move(result));
        }
        return head;
      },
      key);
}

CoTryTask<void> StorageOperator::resolvePendingUpdate(ServiceRequestContext &requestCtx,
                                                      TargetPtr target,
                                                      const ChunkId &chunkId) {
  auto recordGuard = storageResolvePendingRecorder.record();
  auto fail = [&](Status status) {
    XLOGF(ERR, "resolve pending update of chunk {} on {} failed: {}", chunkId, target->targetId, status);
    recordGuard.reportWithCode(status.code());
    return makeError(std::move(status));
  };

  const auto storageTarget = target->storageTarget;
  const auto chunkIds = storageTarget->pendingBatch(chunkId);
  if (chunkIds.empty()) {
    recordGuard.succ();
    co_return Void{};
  }

  // Declared before the reopened writes below, so that those are released first.
  auto chunkLocks = co_await storageTarget->lockChunks(chunkIds, "resolve pending update");
  if (UNLIKELY(requestCtx.callContext && requestCtx.callContext->isExpired())) {
    // Leave it to a request that still has a client waiting, instead of queueing on a slow successor.
    co_return fail(Status(RPCCode::kRequestExpired, "request expired before resolving a pending update"));
  }
  if (storageTarget->pendingBatch(chunkId) != chunkIds) {
    // Changed by another update while waiting for the locks. The caller checks again.
    recordGuard.succ();
    co_return Void{};
  }
  auto current = components_.targetMap.getByChainId(target->vChainId, /* allowOutdatedChainVer = */ true);
  if (UNLIKELY(!current)) {
    co_return fail(std::move(current.error()));
  }
  target = std::move(*current);
  if (UNLIKELY(target->storageTarget != storageTarget || !target->isHead)) {
    co_return fail(Status(StorageClientCode::kRoutingError, "local target is no longer the head of this chain"));
  }

  const auto request = storageTarget->pendingRequest(chunkId);
  UpdateReq req;
  UpdateIO *payloadTail = nullptr;
  CommitContext commitCtx;
  CommitContext *commitTail = nullptr;
  for (const auto &id : chunkIds) {
    CommitContext commit;
    if (auto result = storageTarget->reopenPending(id, commit.chunk); UNLIKELY(!result)) {
      co_return fail(std::move(result.error()));
    }
    const auto *chunk = commit.chunk.writing_chunk();
    const auto &meta = chunk->raw_meta();
    UpdateIO payload;
    payload.key = GlobalKey{target->vChainId, id};
    payload.updateType = chunk->raw_is_remove() ? UpdateType::REMOVE : UpdateType::WRITE;
    payload.updateVer = ChunkVer{meta.chunk_ver};
    if (!chunk->raw_is_remove()) {
      payload.checksum = ChecksumInfo{ChecksumType::CRC32C, ~meta.checksum};
      payload.length = meta.len;
      payload.chunkSize = std::max(512u * 1024, commit.chunk.chunk()->capacity());
    }
    commit.commitIO.key = payload.key;
    commit.commitIO.commitVer = payload.updateVer;
    commit.commitIO.isRemove = chunk->raw_is_remove();
    commit.fullImage = !chunk->raw_is_remove();
    list_concat(req.payload, payloadTail, std::move(payload));
    list_concat(commitCtx, commitTail, std::move(commit));
  }

  UpdateChannel channel;
  if (UNLIKELY(!resolverChannels_.allocate(channel))) {
    co_return fail(Status(StorageClientCode::kResourceBusy, "no channel to resolve a pending update"));
  }
  auto channelGuard = folly::makeGuard([&] { resolverChannels_.release(channel); });
  req.tag = MessageTag{resolverClientId_, RequestId{++resolverRequestId_}, channel};
  req.userInfo = requestCtx.userInfo;
  // An attempt that is still queued on the successor after timing out here must not run once newer updates have
  // changed the chunks. For a removed chunk, the version check alone would not reject it.
  BITFLAGS_SET(req.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER);

  XLOGF(WARNING, "resolve pending update of {} chunks on {}, req {}", chunkIds.size(), target->targetId, req);
  auto forwardResult =
      co_await components_.reliableForwarding.forwardWithRetry(requestCtx,
                                                               req,
                                                               target,
                                                               commitCtx,
                                                               /* allowOutdatedChainVer = */ true,
                                                               config_.resolve_pending_update_timeout());
  if (const auto *error = findBatchError(forwardResult);
      error != nullptr && error->code() != StorageCode::kNoSuccessorTarget) {
    // Keep the versions whatever the reason is: a replica further down may have committed them.
    co_return fail(*error);
  }
  LIST_FOREACH_ZIP_3(result, forwardResult, payload, req.payload, commit, commitCtx) {
    if (!result->lengthInfo) {
      continue;  // no successor
    }
    if (UNLIKELY(commit->commitIO.commitVer != payload->updateVer)) {
      co_return fail(Status(StorageCode::kChunkVersionMismatch,
                            fmt::format("successor has version {} of chunk {}, pending {}",
                                        commit->commitIO.commitVer,
                                        payload->key.chunkId,
                                        payload->updateVer)));
    }
    if (UNLIKELY(!payload->isRemove() && result->checksum != payload->checksum)) {
      co_return fail(Status(StorageClientCode::kChecksumMismatch,
                            fmt::format("successor has checksum {} of chunk {}, pending {}. The replicas differ and "
                                        "have to be resynced",
                                        result->checksum,
                                        payload->key.chunkId,
                                        payload->checksum)));
    }
  }

  auto commitResult = co_await doCommit(requestCtx, commitCtx, req.options, req.featureFlags, storageTarget);
  if (const auto *error = findBatchError(commitResult); UNLIKELY(error != nullptr)) {
    co_return fail(*error);
  }

  std::map<ChunkId, IOResult> results;
  LIST_FOREACH_ZIP(commit, commitResult, payload, req.payload) {
    auto &result = results[payload->key.chunkId];
    copyExceptNext(result, *commit);
    result.lengthInfo = payload->length;
    result.checksum = payload->checksum;
    components_.hotChunkCache.invalidate(HotChunkCache::makeKey(payload->key.vChainId.chainId, payload->key.chunkId));
  }
  if (request && request->requestId != RequestId{0}) {
    // Publish the result before the locks are released, so that a waiting retry finds it.
    const auto key = resolvedUpdateKey(*request, target->vChainId.chainId);
    resolvedUpdates_.withLock(
        [&](ResolvedUpdates &updates) {
          if (auto it = updates.find(key); it != updates.end()) {
            // The chunks of a range operation can be resolved separately.
            results.merge(it->second);
          }
          updates.set(key, std::move(results));
        },
        key);
    hasResolvedUpdates_.store(true, std::memory_order_relaxed);
  }
  recordGuard.succ();
  co_return Void{};
}

CoTask<IOResult> StorageOperator::doPersist(ServiceRequestContext &requestCtx,
                                            CommitContext &commitCtx,
                                            const UpdateOptions &updateOptions,
                                            uint32_t featureFlags,
                                            const std::shared_ptr<StorageTarget> &target) {
  auto recordGuard = storageDoPersistRecoder.record();
  UpdateJob job(requestCtx, commitCtx, updateOptions, target, UpdateJob::MetadataOp::Persist);
  if (BITFLAGS_CONTAIN(featureFlags, FeatureFlags::BYPASS_DISKIO)) {
    IOResult *tail = nullptr;
    LIST_FOREACH(item, commitCtx) {
      IOResult r{};
      r.lengthInfo = 0;
      list_concat(job.result(), tail, std::move(r));
    }
    job.setResult(0);
  } else {
    co_await updateWorker_.enqueue(&job);
    co_await job.complete();
  }
  if (LIKELY(bool(job.result().lengthInfo))) {
    recordGuard.succ();
  } else {
    auto code = job.result().lengthInfo.error().code();
    recordGuard.reportWithCode(code);
    offlineDiskOnWriteError(target, job.result().lengthInfo.error(), "persist", UpdateChecksumMismatchSource::Unknown);
  }
  co_return job.result();
}

CoTask<IOResult> StorageOperator::doCommit(ServiceRequestContext &requestCtx,
                                           CommitContext &commitCtx,
                                           const UpdateOptions &updateOptions,
                                           uint32_t featureFlags,
                                           const std::shared_ptr<StorageTarget> &target) {
  auto recordGuard = storageDoCommitRecoder.record();
  UpdateJob job(requestCtx, commitCtx, updateOptions, target);
  if (BITFLAGS_CONTAIN(featureFlags, FeatureFlags::BYPASS_DISKIO)) {
    IOResult *tail = nullptr;
    LIST_FOREACH(item, commitCtx) {
      IOResult r{};
      r.lengthInfo = 0;
      r.commitVer = item->commitIO.commitVer;
      r.commitChainVer = item->commitIO.commitChainVer;
      r.etag = "BYPASSED";
      list_concat(job.result(), tail, std::move(r));
    }
    job.setResult(0);
  } else {
    co_await updateWorker_.enqueue(&job);
    co_await job.complete();
  }
  if (LIKELY(bool(job.result().lengthInfo))) {
    recordGuard.succ();
  } else {
    auto code = job.result().lengthInfo.error().code();
    recordGuard.reportWithCode(code);
    offlineDiskOnWriteError(target, job.result().lengthInfo.error(), "commit", UpdateChecksumMismatchSource::Unknown);
  }
  co_return job.result();
}

void StorageOperator::offlineDiskOnWriteError(const std::shared_ptr<StorageTarget> &target,
                                              const Status &error,
                                              std::string_view phase,
                                              UpdateChecksumMismatchSource checksumMismatchSource) {
  const auto code = error.code();
  const bool storedDataChecksumMismatch =
      code == StorageCode::kChecksumMismatch && checksumMismatchSource == UpdateChecksumMismatchSource::StoredDataRead;
  const bool metadataReadFailure = code == StorageCode::kChunkMetadataGetError;
  const bool metadataWriteFailure = code == StorageCode::kChunkMetadataSetError;
  const bool diskReadFailure = code == StorageCode::kChunkReadFailed;
  const bool diskWriteFailure = code == StorageCode::kChunkWriteFailed;
  if (!metadataReadFailure && !metadataWriteFailure && !diskReadFailure && !diskWriteFailure &&
      !storedDataChecksumMismatch) {
    return;
  }

  auto path = target->path().parent_path();
  if (storedDataChecksumMismatch) {
    XLOGF(CRITICAL, "offline disk {} because update read checksum mismatch: {}", path, error);
    components_.targetMap.offlineTargets(path, "read_checksum_mismatch");
    return;
  }
  auto eventType = metadataReadFailure || metadataWriteFailure ? ImportantEvent::Type::RocksDBFailure
                   : diskReadFailure                           ? ImportantEvent::Type::DiskReadFailure
                                                               : ImportantEvent::Type::DiskWriteFailure;
  auto operation = metadataReadFailure    ? "metadata_read"
                   : metadataWriteFailure ? "metadata_write"
                   : diskReadFailure      ? "read_for_write"
                                          : "write";
  ImportantEvent::reportNoexcept(eventType, "storage_operator", [&](ImportantEvent &event) {
    event.addField("operation", operation)
        .addField("phase", std::string(phase))
        .addField("target_id", fmt::format("{}", target->targetId()))
        .addField("chain_id", target->chainId().toUnderType())
        .addField("disk_index", target->diskIndex())
        .addField("disk_path", path.string())
        .addField("target_path", target->path().string())
        .addField("status_code", static_cast<int64_t>(code))
        .addField("error", fmt::format("{}", error))
        .addMetricTag(monitor::TagKey::kTag, operation);
  });
  XLOGF(CRITICAL, "offline disk {} because of {} error: {}", path, phase, error);
  components_.targetMap.offlineTargets(path,
                                       metadataReadFailure || metadataWriteFailure ? "rocksdb_failure" : "disk_error");
}

Result<std::vector<std::pair<ChunkId, ChunkMetadata>>> StorageOperator::doQuery(ServiceRequestContext &requestCtx,
                                                                                const VersionedChainId &vChainId,
                                                                                const ChunkIdRange &chunkIdRange) {
  auto recordGuard = storageDoQueryRecoder.record();
  // get target for chunk query from client.
  auto targetResult = components_.targetMap.getByChainId(vChainId);
  if (UNLIKELY(targetResult.hasError())) {
    recordGuard.reportWithCode(targetResult.error().code());
    RETURN_ERROR(targetResult);
  }
  auto &target = *targetResult;

  auto queryResult = FAULT_INJECTION_POINT(requestCtx.debugFlags.injectServerError(),
                                           makeError(StorageCode::kChunkMetadataGetError),
                                           target->storageTarget->queryChunks(chunkIdRange));

  if (LIKELY(bool(queryResult))) {
    storageNumChunksInQueryRes.addSample(queryResult->size());
    recordGuard.succ();
  } else {
    recordGuard.reportWithCode(queryResult.error().code());
  }

  return queryResult;
}

// returns number of processed chunks on success
CoTryTask<uint32_t> StorageOperator::processQueryResults(ServiceRequestContext &requestCtx,
                                                         const VersionedChainId &vChainId,
                                                         const ChunkIdRange &chunkIdRange,
                                                         ChunkMetadataProcessor processor,
                                                         bool &moreChunksInRange) {
  const uint32_t numChunksToProcess = chunkIdRange.maxNumChunkIdsToProcess
                                          ? std::min(chunkIdRange.maxNumChunkIdsToProcess, UINT32_MAX - 1)
                                          : (UINT32_MAX - 1);
  const uint32_t maxNumResultsPerQuery = config_.max_num_results_per_query();
  ChunkIdRange currentRange = {chunkIdRange.begin, chunkIdRange.end, 0};
  uint32_t numQueryResults = 0;
  Status status(StatusCode::kOK);

  while (true) {
    currentRange.maxNumChunkIdsToProcess = std::min(numChunksToProcess - numQueryResults + 1, maxNumResultsPerQuery);

    auto queryResult = doQuery(requestCtx, vChainId, currentRange);

    if (UNLIKELY(queryResult.hasError())) {
      status = queryResult.error();
      goto exit;
    }

    for (const auto &[chunkId, metadata] : *queryResult) {
      if (numQueryResults < numChunksToProcess) {
        auto result = co_await processor(chunkId, metadata);

        if (UNLIKELY(result.hasError())) {
          status = result.error();
          goto exit;
        }
      }

      numQueryResults++;

      if (numQueryResults >= numChunksToProcess + 1) {
        XLOGF(DBG5,
              "Enough chunks in range found, number of results: {}/{}, current range: {}",
              numQueryResults,
              numChunksToProcess,
              currentRange);
        goto exit;
      }
    }

    if (queryResult->size() < currentRange.maxNumChunkIdsToProcess) {
      XLOGF(DBG5,
            "No more chunk in range, number of results: {}/{}, current range: {}",
            numQueryResults,
            numChunksToProcess,
            currentRange);
      goto exit;
    } else {
      // there could be more chunks in the range, update range for next query
      const auto &[chunkId, _] = *(queryResult->crbegin());
      currentRange.advancePast(chunkId);
    }
  }

exit:
  if (status.code() != StatusCode::kOK) {
    XLOGF(ERR,
          "Failed to process chunk metadata in range: {}, error {}, {} chunks processed before failure",
          chunkIdRange,
          status,
          numQueryResults);
    co_return makeError(status);
  }

  moreChunksInRange = numQueryResults > numChunksToProcess;

  XLOGF(DBG3,
        "Processed metadata of {} chunks in range: {}, more chunks: {}",
        numQueryResults,
        chunkIdRange,
        moreChunksInRange);
  co_return std::min(numQueryResults, numChunksToProcess);
}

// A prepared version records the request that wrote it. The operations of a batched RPC are independent requests.
static ServiceRequestContext withOperationTag(const ServiceRequestContext &rpcCtx,
                                              const MessageTag &tag,
                                              uint32_t retryCount) {
  return {rpcCtx.requestType, tag, retryCount, rpcCtx.userInfo, rpcCtx.debugFlags, rpcCtx.callContext};
}

CoTask<IOResult> StorageOperator::doTruncate(ServiceRequestContext &rpcCtx,
                                             const TruncateChunkOp &op,
                                             flat::UserInfo userInfo,
                                             uint32_t featureFlags) {
  auto requestCtx = withOperationTag(rpcCtx, op.tag, op.retryCount);
  auto recordGuard = storageDoTruncateRecoder.record();
  UpdateIO updateIO{0 /*offset*/,
                    op.chunkLen,
                    op.chunkSize,
                    GlobalKey{op.vChainId, op.chunkId},
                    {} /*rdmabuf*/,
                    ChunkVer(0) /*updateVer*/,
                    op.onlyExtendChunk ? UpdateType::EXTEND : UpdateType::TRUNCATE,
                    ChecksumInfo{ChecksumType::NONE, 0}};
  UpdateReq updateReq{updateIO, {}, op.tag, op.retryCount, userInfo, featureFlags};
  updateReq.options.fromClient = true;

  // get target for truncate from client.
  auto targetResult = components_.targetMap.getByChainId(op.vChainId);
  if (UNLIKELY(!targetResult)) {
    IOResult rsp;
    rsp.lengthInfo = makeError(std::move(targetResult.error()));
    recordGuard.reportWithCode(rsp.lengthInfo.error().code());
    co_return rsp;
  }
  auto target = std::move(*targetResult);
  applyHeadDeduplicationPolicy(updateReq, *target);

  auto updateRes = co_await components_.reliableUpdate.update(requestCtx, updateReq, nullptr /*ibSocket*/, target);

  XLOGF_IF(ERR,
           updateRes.lengthInfo.hasError(),
           "Failed to truncate chunk {} on {}, tag: {}, result: {}",
           updateIO.key.chunkId,
           updateIO.key.vChainId.chainId,
           updateReq.tag,
           updateRes);
  XLOGF_IF(INFO,
           !updateRes.lengthInfo.hasError(),
           "Truncated chunk {} on {}, tag: {}, result: {}",
           updateIO.key.chunkId,
           updateIO.key.vChainId.chainId,
           updateReq.tag,
           updateRes);

  if (LIKELY(bool(updateRes.lengthInfo))) {
    recordGuard.succ();
  } else {
    recordGuard.reportWithCode(updateRes.lengthInfo.error().code());
  }
  co_return updateRes;
}

CoTask<IOResult> StorageOperator::doRemove(ServiceRequestContext &rpcCtx,
                                           const RemoveChunksOp &op,
                                           flat::UserInfo userInfo,
                                           uint32_t featureFlags) {
  auto requestCtx = withOperationTag(rpcCtx, op.tag, op.retryCount);
  auto recordGuard = storageDoRemoveRecoder.record();
  // this method requires that the chunk id range specifies one chunk
  assert(op.chunkIdRange.begin == op.chunkIdRange.end);
  UpdateIO updateIO{0 /*offset*/,
                    0 /*length*/,
                    0 /*chunkSize*/,
                    GlobalKey{op.vChainId, op.chunkIdRange.begin},
                    {} /*rdmabuf*/,
                    ChunkVer(0) /*updateVer*/,
                    UpdateType::REMOVE,
                    ChecksumInfo{ChecksumType::NONE, 0}};
  updateIO.flags = op.flags;
  updateIO.expectedTag = op.expectedTag;
  updateIO.maxAccessTimestamp = op.maxAccessTimestamp;
  UpdateReq updateReq{updateIO, {}, op.tag, op.retryCount, userInfo, featureFlags};
  updateReq.options.fromClient = true;

  // get target for remove from client.
  auto targetResult = components_.targetMap.getByChainId(op.vChainId);

  if (UNLIKELY(!targetResult)) {
    IOResult rsp;
    rsp.lengthInfo = makeError(std::move(targetResult.error()));
    recordGuard.reportWithCode(rsp.lengthInfo.error().code());
    co_return rsp;
  }
  auto target = std::move(*targetResult);
  applyHeadDeduplicationPolicy(updateReq, *target);

  IOResult updateRes;

  if (op.tag.channel.id == ChannelId{0}) {
    updateRes = co_await handleUpdate(requestCtx, updateReq, nullptr /*ibSocket*/, target);
  } else {
    updateRes = co_await components_.reliableUpdate.update(requestCtx, updateReq, nullptr /*ibSocket*/, target);
  }

  XLOGF_IF(ERR,
           updateRes.lengthInfo.hasError(),
           "Failed to remove chunk {} on {}, tag: {}, result: {}",
           updateIO.key.chunkId,
           updateIO.key.vChainId.chainId,
           updateReq.tag,
           updateRes);
  XLOGF_IF(INFO,
           !updateRes.lengthInfo.hasError(),
           "Removed chunk {} on {}, tag: {}, result: {}",
           updateIO.key.chunkId,
           updateIO.key.vChainId.chainId,
           updateReq.tag,
           updateRes);

  if (LIKELY(bool(updateRes.lengthInfo))) {
    recordGuard.succ();
  } else {
    recordGuard.reportWithCode(updateRes.lengthInfo.error().code());
  }
  co_return updateRes;
}

CoTryTask<QueryLastChunkRsp> StorageOperator::queryLastChunk(ServiceRequestContext &requestCtx,
                                                             const QueryLastChunkReq &req) {
  XLOGF(DBG3, "Query request {} with {} ops", fmt::ptr(&req), req.payloads.size());

  QueryLastChunkRsp rsp;
  rsp.results.resize(req.payloads.size());

  robin_hood::unordered_map<VersionedChainId, std::pair<std::vector<ChunkIdRange>, std::vector<size_t>>>
      chunkIdRangesMap;

  for (auto [idx, payload] : folly::enumerate(req.payloads)) {
    const auto &range = payload.chunkIdRange;
    if (range.begin.isOrdered() && range.begin < range.end && range.end != range.begin.rangeEndForCurrentChunk()) {
      rsp.results[idx].statusCode =
          makeError(StatusCode::kInvalidArg, "queryLastChunk does not support ordered chunk ID ranges; use listChunks");
      continue;
    }
    auto &pair = chunkIdRangesMap[payload.vChainId];
    auto chunkIdRange = payload.chunkIdRange;
    if (chunkIdRange.maxNumChunkIdsToProcess < UINT32_MAX) {
      ++chunkIdRange.maxNumChunkIdsToProcess;
    }
    pair.first.push_back(chunkIdRange);
    pair.second.push_back(idx);
  }

  for (auto &[vChainId, pair] : chunkIdRangesMap) {
    auto &[ranges, indices] = pair;

    auto targetResult = components_.targetMap.getByChainId(vChainId);
    CO_RETURN_ON_ERROR(targetResult);
    auto target = std::move(*targetResult);

    auto queryResult = target->storageTarget->batchQueryChunks(ranges);
    if (UNLIKELY(queryResult.hasError())) {
      for (auto idx : indices) {
        rsp.results[idx].statusCode = makeError(queryResult.error());
      }
    } else {
      auto vec = std::move(*queryResult);
      for (auto [i, idx] : folly::enumerate(indices)) {
        auto &queryResult = rsp.results[idx];
        queryResult.statusCode = Void{};

        for (auto &[chunkId, metadata] : vec[i]) {
          if (queryResult.totalNumChunks >= req.payloads[idx].chunkIdRange.maxNumChunkIdsToProcess) {
            queryResult.moreChunksInRange = true;
            break;
          }

          if (queryResult.lastChunkId.data().empty() || queryResult.lastChunkId < chunkId) {
            queryResult.lastChunkId = chunkId;
            queryResult.lastChunkLen = metadata.size;
          }

          queryResult.totalChunkLen += metadata.size;
          queryResult.totalNumChunks++;
        }
      }
    }
  }

  co_return rsp;
}

CoTryTask<TruncateChunksRsp> StorageOperator::truncateChunks(ServiceRequestContext &requestCtx,
                                                             const TruncateChunksReq &req) {
  XLOGF(INFO, "Truncate request {} with {} ops", fmt::ptr(&req), req.payloads.size());

  size_t numTruncatedChunks = 0;
  TruncateChunksRsp rsp;
  rsp.results.reserve(req.payloads.size());

  for (const auto &payload : req.payloads) {
    auto result = co_await doTruncate(requestCtx, payload, req.userInfo, req.featureFlags);
    rsp.results.push_back(result);
    numTruncatedChunks += result.lengthInfo.hasValue();
  }

  XLOGF(INFO, "Truncate request {}: {}/{} chunks truncated", fmt::ptr(&req), numTruncatedChunks, req.payloads.size());
  co_return rsp;
}

CoTryTask<RemoveChunksRsp> StorageOperator::removeChunks(ServiceRequestContext &requestCtx,
                                                         const RemoveChunksReq &req) {
  auto recordGuard = storageReqRemoveChunksRecoder.record();
  XLOGF(DBG7, "Remove request {} with {} ops", fmt::ptr(&req), req.payloads.size());

  RemoveChunksRsp rsp;
  rsp.results.reserve(req.payloads.size());

  for (const auto &payload : req.payloads) {
    auto recordGuard = storageRemoveRangeRecoder.record();
    RemoveChunksResult removeRes{Void{}, 0 /*numChunksRemoved*/, false /*moreChunksInRange*/};
    auto removeOp = payload;

    auto removeChunk = [req, &requestCtx, &removeOp, &removeRes, this](
                           const ChunkId &chunkId,
                           const ChunkMetadata &metadata) -> CoTryTask<void> {
      removeOp.chunkIdRange = {chunkId, chunkId};

      auto result = co_await doRemove(requestCtx, removeOp, req.userInfo, req.featureFlags);

      if (result.lengthInfo.hasError()) {
        if (result.lengthInfo.error().code() == StorageCode::kChunkMetadataNotFound) {
          XLOGF(WARN,
                "Chunk {} on {} is already removed by another concurrent remove request",
                chunkId,
                removeOp.vChainId.chainId);
        } else {
          co_return makeError(result.lengthInfo.error());
        }
      } else {
        removeRes.numChunksRemoved++;
      }

      removeOp.tag.channel.seqnum++;  // increment the sequence number for next remove
      co_return Void{};
    };

    XLOGF(DBG3, "Remove request {}: start to remove chunks in range: {}", fmt::ptr(&req), payload.chunkIdRange);

    auto processResult = co_await processQueryResults(requestCtx,
                                                      payload.vChainId,
                                                      payload.chunkIdRange,
                                                      removeChunk,
                                                      removeRes.moreChunksInRange);

    if (UNLIKELY(processResult.hasError())) {
      removeRes.statusCode = makeError(processResult.error());
      recordGuard.reportWithCode(processResult.error().code());
    } else {
      storageNumChunksRemoved.addSample(removeRes.numChunksRemoved);
      recordGuard.succ();
    }

    XLOGF(DBG7,
          "Remove request {}: removed {} chunks in range {}, result: {}",
          fmt::ptr(&req),
          removeRes.numChunksRemoved,
          payload.chunkIdRange,
          removeRes);

    rsp.results.push_back(removeRes);
  }

  recordGuard.succ();
  co_return rsp;
}

CoTryTask<TargetSyncInfo> StorageOperator::syncStart(serde::CallContext &ctx, const SyncStartReq &req) {
  auto recordGuard = syncStartRecorder.record();

  SemaphoreGuard guard(syncStartSemaphore_);
  co_await guard.coWait();
  if (UNLIKELY(ctx.isExpired())) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "sync start expired while waiting for admission");
  }
  const auto elapsed = ctx.elapsedSinceReceived();
  const auto remaining = ctx.remainingTime();
  if (UNLIKELY(remaining && elapsed >= *remaining)) {
    guard.release();
    auto msg = fmt::format("sync start {} rejected after consuming half of its timeout (elapsed {}, remaining {})",
                           req,
                           elapsed,
                           *remaining);
    XLOG(WARN, msg);
    recordGuard.reportWithCode(StorageClientCode::kResourceBusy);
    co_return makeError(StorageClientCode::kResourceBusy, std::move(msg));
  }

  // get target for sync start from predecessor.
  auto targetResult = components_.targetMap.getByChainId(req.vChainId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("sync start {} get target failed: {}", req, targetResult.error());
    XLOG(ERR, msg);
    recordGuard.reportWithCode(targetResult.error().code());
    co_return makeError(std::move(targetResult.error()));
  }

  auto target = std::move(*targetResult);
  auto targetId = target->targetId;

  if (UNLIKELY(target->publicState != flat::PublicTargetState::SYNCING)) {
    auto msg = fmt::format("target {} check state failed: {}", targetId, magic_enum::enum_name(target->publicState));
    XLOG(ERR, msg);
    recordGuard.reportWithCode(StorageCode::kSyncStartFailed);
    co_return makeError(StorageCode::kSyncStartFailed, std::move(msg));
  }

  if (UNLIKELY(target->localState != hf3fs::flat::LocalTargetState::ONLINE)) {
    auto msg = fmt::format("target {} check state failed: {}", targetId, serde::toJsonString(target->localState));
    XLOG(ERR, msg);
    recordGuard.reportWithCode(StorageCode::kSyncStartFailed);
    co_return makeError(StorageCode::kSyncStartFailed, std::move(msg));
  }

  TargetSyncInfo info;
  auto result = target->storageTarget->getAllMetadata(info.metas);
  if (UNLIKELY(!result)) {
    XLOGF(ERR, "sync start {} failed: {}", req, result.error());
    recordGuard.reportWithCode(result.error().code());
    co_return makeError(std::move(result.error()));
  }
  if (UNLIKELY(ctx.isExpired())) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "sync start expired while collecting metadata");
  }

  // re-check current chain version.
  targetResult = components_.targetMap.getByChainId(req.vChainId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("sync start {} get target failed: {}", req, targetResult.error());
    XLOG(ERR, msg);
    recordGuard.reportWithCode(targetResult.error().code());
    co_return makeError(std::move(targetResult.error()));
  }

  if (req.rdmaPull.valid() && ctx.transport() && ctx.transport()->ibSocket()) {
    auto metadataCount = info.metas.size();
    std::string bytes;
    {
      auto serializeGuard = syncStartSerializeMetadataRecorder.record();
      bytes = serde::serialize(info.metas);
      serializeGuard.succ();
    }
    ChunkMetaVector{}.swap(info.metas);
    auto maxTransferBytes =
        std::min<uint64_t>(req.rdmaPull.maxTotalBytes, components_.config.rdma_pull().max_transfer_size());
    if (UNLIKELY(bytes.size() > maxTransferBytes)) {
      recordGuard.reportWithCode(StatusCode::kInvalidArg);
      co_return makeError(StatusCode::kInvalidArg, "sync start metadata exceeds RDMA pull limit");
    }

    std::string compressed;
    std::string_view transferBytes = bytes;
    if (req.acceptCompressedRdmaPull && config_.sync_start_compression_level() != 0) {
      auto compressionGuard = syncStartCompressMetadataRecorder.record();
      compressed.resize(ZSTD_compressBound(bytes.size()));
      auto size = ZSTD_compress(compressed.data(),
                                compressed.size(),
                                bytes.data(),
                                bytes.size(),
                                config_.sync_start_compression_level());
      if (UNLIKELY(ZSTD_isError(size))) {
        compressionGuard.reportWithCode(StatusCode::kDataCorruption);
        auto msg = fmt::format("sync start {} Zstd compression failed: {}", req.vChainId, ZSTD_getErrorName(size));
        XLOG(ERR, msg);
        recordGuard.reportWithCode(StatusCode::kDataCorruption);
        co_return makeError(StatusCode::kDataCorruption, std::move(msg));
      }
      if (size < bytes.size()) {
        compressed.resize(size);
        transferBytes = compressed;
        info.rdmaPullCompression = SyncStartCompression::ZSTD;
        info.rdmaPullUncompressedBytes = bytes.size();
      } else {
        compressed.clear();
      }
      compressionGuard.succ();
    }

    auto pullGuard = syncStartRdmaPullRecorder.record();
    auto pullResult = co_await components_.rdmaPullSender.send(ctx, req.rdmaPull, transferBytes);
    if (UNLIKELY(!pullResult)) {
      pullGuard.reportWithCode(pullResult.error().code());
      recordGuard.reportWithCode(pullResult.error().code());
      co_return makeError(std::move(pullResult.error()));
    }
    pullGuard.succ();
    XLOGF(INFO,
          "sync start {} transferred {} metadata records in {} segments: serialized {}, wire {}, compression {}",
          req.vChainId,
          metadataCount,
          pullResult->segmentCount,
          bytes.size(),
          pullResult->totalBytes,
          magic_enum::enum_name(info.rdmaPullCompression));
    info.rdmaPull = std::move(*pullResult);

    // The transfer may be much longer than metadata collection. A changed chain
    // invalidates the received bytes because the original RPC is the commit point.
    targetResult = components_.targetMap.getByChainId(req.vChainId);
    if (UNLIKELY(!targetResult)) {
      auto msg = fmt::format("sync start {} get target failed after transfer: {}", req, targetResult.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(targetResult.error().code());
      co_return makeError(std::move(targetResult.error()));
    }
  }

  recordGuard.succ();
  co_return Result<TargetSyncInfo>(std::move(info));
}

CoTryTask<SyncChunkPage> StorageOperator::syncScan(serde::CallContext &ctx, const SyncScanReq &req) {
  auto recordGuard = syncScanRecorder.record();
  if (UNLIKELY(!req.begin.valid() || !req.upperBound.valid() || req.begin > req.upperBound || req.maxCommitted == 0)) {
    recordGuard.reportWithCode(StatusCode::kInvalidArg);
    co_return makeError(StatusCode::kInvalidArg, "invalid sync scan range or committed limit");
  }

  SemaphoreGuard guard(syncStartSemaphore_);
  co_await guard.coWait();
  if (UNLIKELY(ctx.isExpired())) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "sync scan expired while waiting for admission");
  }
  const auto elapsed = ctx.elapsedSinceReceived();
  const auto remaining = ctx.remainingTime();
  if (UNLIKELY(remaining && elapsed >= *remaining)) {
    guard.release();
    auto msg = fmt::format("sync scan {} rejected after consuming half of its timeout (elapsed {}, remaining {})",
                           req,
                           elapsed,
                           *remaining);
    XLOG(WARN, msg);
    recordGuard.reportWithCode(StorageClientCode::kResourceBusy);
    co_return makeError(StorageClientCode::kResourceBusy, std::move(msg));
  }

  auto findTarget = [&]() -> Result<std::shared_ptr<const Target>> {
    auto target = components_.targetMap.getByChainId(req.vChainId);
    if (!target) return makeError(std::move(target.error()));
    if ((*target)->targetId != req.targetId || (*target)->vChainId != req.vChainId ||
        (*target)->publicState != flat::PublicTargetState::SYNCING ||
        (*target)->localState != flat::LocalTargetState::ONLINE) {
      return makeError(StorageCode::kSyncStartFailed, "sync scan target identity or state changed");
    }
    return target;
  };

  auto target = findTarget();
  if (UNLIKELY(!target)) {
    recordGuard.reportWithCode(target.error().code());
    co_return makeError(std::move(target.error()));
  }
  const auto storageTarget = (*target)->storageTarget;
  auto page = storageTarget->querySyncChunkPage(req.begin, req.upperBound, req.maxCommitted);
  if (UNLIKELY(!page)) {
    recordGuard.reportWithCode(page.error().code());
    co_return makeError(std::move(page.error()));
  }
  if (UNLIKELY(ctx.isExpired())) {
    recordGuard.reportWithCode(RPCCode::kRequestExpired);
    co_return makeError(RPCCode::kRequestExpired, "sync scan expired while collecting metadata");
  }

  target = findTarget();
  if (UNLIKELY(!target)) {
    recordGuard.reportWithCode(target.error().code());
    co_return makeError(std::move(target.error()));
  }
  if (UNLIKELY((*target)->storageTarget != storageTarget)) {
    recordGuard.reportWithCode(StorageCode::kSyncStartFailed);
    co_return makeError(StorageCode::kSyncStartFailed, "sync scan target was reloaded during metadata collection");
  }
  auto validated = validateSyncChunkPage(*page, req.begin, req.upperBound);
  if (UNLIKELY(!validated)) {
    recordGuard.reportWithCode(validated.error().code());
    co_return makeError(std::move(validated.error()));
  }
  recordGuard.succ();
  co_return std::move(page);
}

CoTryTask<SyncDoneRsp> StorageOperator::syncDone(const SyncDoneReq &req, const serde::CallContext *ctx) {
  auto recordGuard = syncDoneRecorder.record();
  if (auto target = components_.targetMap.getByChainId(req.vChainId); UNLIKELY(!target)) {
    recordGuard.reportWithCode(target.error().code());
    co_return makeError(std::move(target.error()));
  }
  auto result = components_.targetMap.syncReceiveDone(req.vChainId, ctx);
  if (UNLIKELY(!result)) {
    XLOGF(ERR, "sync done {} failed: {}", req, result.error());
    recordGuard.reportWithCode(result.error().code());
    co_return makeError(std::move(result.error()));
  }
  recordGuard.succ();
  SyncDoneRsp rsp;
  rsp.result.lengthInfo = 0;
  co_return rsp;
}

CoTryTask<SpaceInfoRsp> StorageOperator::spaceInfo(const SpaceInfoReq &req) {
  auto spaceInfoResult = components_.storageTargets.spaceInfos(req.force);
  if (UNLIKELY(!spaceInfoResult)) {
    co_return makeError(std::move(spaceInfoResult.error()));
  }
  SpaceInfoRsp rsp;
  rsp.spaceInfos = std::move(*spaceInfoResult);
  const auto diskRates = userQosLimiter_.diskRatesSnapshot();
  for (uint32_t diskIndex = 0; diskIndex < rsp.spaceInfos.size(); ++diskIndex) {
    rsp.spaceInfos[diskIndex].qosRuleIndex = UserQosLimiter::matchedRuleIndex(diskIndex, diskRates);
  }
  co_return rsp;
}

CoTryTask<ChunkEngineUsageRsp> StorageOperator::chunkEngineUsage(const ChunkEngineUsageReq &) {
  ChunkEngineUsageRsp rsp;
  const auto &engines = components_.storageTargets.engines();
  const auto &targetPaths = components_.storageTargets.targetPaths();
  const auto targetMap = components_.targetMap.snapshot();
  std::vector<bool> diskErrors(engines.size(), false);
  for (const auto &[targetId, target] : targetMap->getTargets()) {
    if (target.diskError && target.diskIndex < diskErrors.size()) {
      diskErrors[target.diskIndex] = true;
    }
  }
  for (auto i = 0ul; i < engines.size(); ++i) {
    ChunkEngineUsagePerDisk diskUsage;
    diskUsage.diskIndex = static_cast<uint32_t>(i);
    diskUsage.diskPath = i < targetPaths.size() ? targetPaths[i].string() : std::string{};
    diskUsage.diskError = diskErrors[i];

    std::vector<uint64_t> chunkSizeList;
    std::vector<chunk_engine::RawUsedSize> usedSizeList;
    engines[i]->raw_count_chunk_sizes(chunkSizeList, usedSizeList);

    for (auto j = 0ul; j < chunkSizeList.size(); ++j) {
      ChunkEngineUsageBySize bySize;
      bySize.chunkSize = chunkSizeList[j];
      bySize.positionCount = usedSizeList[j].position_count;
      bySize.allocatedSize = usedSizeList[j].allocated_size;
      bySize.reservedSize = usedSizeList[j].reserved_size;
      bySize.fullGroups = usedSizeList[j].full_groups;
      bySize.activeGroups = usedSizeList[j].active_groups;
      bySize.emptyGroups = usedSizeList[j].empty_groups;
      diskUsage.usageBySize.push_back(std::move(bySize));
    }
    rsp.disks.push_back(std::move(diskUsage));
  }
  co_return rsp;
}

CoTryTask<QueryChunkRsp> StorageOperator::queryChunk(const QueryChunkReq &req) {
  // get target for query chunk from client.
  auto targetResult = components_.targetMap.getByChainId(VersionedChainId{req.chainId, {}}, true);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("queryChunk {} get target failed: {}", req, targetResult.error());
    XLOG(ERR, msg);
    co_return makeError(std::move(targetResult.error()));
  }

  QueryChunkRsp rsp;
  rsp.target = **targetResult;
  if (rsp.target.storageTarget && !req.chunkId.data().empty()) {
    rsp.meta = rsp.target.storageTarget->queryChunk(req.chunkId);
  }
  rsp.target.storageTarget = nullptr;
  rsp.target.weakStorageTarget.reset();
  co_return rsp;
}

CoTryTask<GetAllChunkMetadataRsp> StorageOperator::getAllChunkMetadata(const GetAllChunkMetadataReq &req,
                                                                       const serde::CallContext *ctx) {
  if (req.pageSize > kMaxChunkMetadataPageSize) {
    co_return MAKE_ERROR_F(StatusCode::kInvalidArg,
                           "metadata page size {} exceeds {}",
                           req.pageSize,
                           kMaxChunkMetadataPageSize);
  }
  SemaphoreGuard guard(syncStartSemaphore_);
  co_await guard.coWait();

  auto targetResult = req.vChainId.chainId != ChainId{} ? components_.targetMap.getByChainId(req.vChainId)
                                                        : components_.targetMap.getByTargetId(req.targetId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("get all chunk metadata: {}, get target failed: {}", req, targetResult.error());
    XLOG(ERR, msg);
    co_return makeError(std::move(targetResult.error()));
  }

  auto target = std::move(*targetResult);
  auto targetId = target->targetId;

  const bool paginated = req.pageSize != 0;
  if (paginated && req.targetId != TargetId{} && req.targetId != targetId) {
    co_return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                           "expected target {} for {}, found {}",
                           req.targetId,
                           req.vChainId,
                           targetId);
  }
  if (!target->storageTarget) {
    co_return makeError(StorageCode::kTargetOffline, fmt::format("target {} is offline", targetId));
  }

  if (target->publicState != flat::PublicTargetState::SERVING && !req.ignoreTargetState) {
    auto msg = fmt::format("target {} check state failed: {}", targetId, magic_enum::enum_name(target->publicState));
    XLOG(ERR, msg);
    co_return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }

  if (target->localState != hf3fs::flat::LocalTargetState::UPTODATE && !req.ignoreTargetState) {
    auto msg = fmt::format("target {} check state failed: {}", targetId, serde::toJsonString(target->localState));
    XLOG(ERR, msg);
    co_return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }

  if (ctx && ctx->isExpired()) {
    co_return makeError(RPCCode::kRequestExpired, "getAllChunkMetadata expired before scanning target");
  }
  Result<GetAllChunkMetadataRsp> response = GetAllChunkMetadataRsp{};
  const auto maxCount =
      paginated ? std::min(req.pageSize + 1, kMaxChunkMetadataPageSize) : std::numeric_limits<uint32_t>::max();
  auto result =
      target->storageTarget->getAllMetadata(response->chunkMetaVec, paginated ? &req.begin : nullptr, maxCount);
  if (UNLIKELY(!result)) {
    XLOGF(ERR, "get all chunk metadata, {} failed: {}", req, result.error());
    co_return makeError(std::move(result.error()));
  }

  if (paginated) {
    response->paginated = true;
    if (response->chunkMetaVec.size() > req.pageSize) {
      response->nextBegin = std::move(response->chunkMetaVec.back().chunkId);
      response->chunkMetaVec.pop_back();
    } else if (response->chunkMetaVec.size() == kMaxChunkMetadataPageSize) {
      // A maximum-size page has no room for a lookahead record in the engine scan.
      auto next = target->storageTarget->nextMetadataChunkId(response->chunkMetaVec.back().chunkId);
      CO_RETURN_ON_ERROR(next);
      response->nextBegin = std::move(*next);
    }
  }
  const auto serializedSize = serde::serializeLength(response);
  if (UNLIKELY(serializedSize > net::kMessageMaxSize)) {
    co_return MAKE_ERROR_F(StatusCode::kInvalidArg,
                           "getAllChunkMetadata for target {}: serialized response is {} bytes, limit is {}",
                           targetId,
                           serializedSize,
                           net::kMessageMaxSize);
  }
  co_return std::move(response);
}

CoTryTask<ListChunksRsp> StorageOperator::listChunks(ServiceRequestContext &requestCtx, const ListChunksReq &req) {
  XLOGF(DBG3, "List requests {} with {} ops", fmt::ptr(&req), req.payloads.size());

  ListChunksRsp rsp;
  rsp.results.resize(req.payloads.size());

  robin_hood::unordered_map<VersionedChainId, std::pair<std::vector<ChunkIdRange>, std::vector<size_t>>>
      chunkIdRangesMap;

  for (auto [idx, payload] : folly::enumerate(req.payloads)) {
    if (payload.timestampRange.has_value()) {
      auto guard = storageListChunksByTimestampRecoder.record();

      auto &listResult = rsp.results[idx];
      auto result = [this, &payload = payload, &listResult, &guard]() -> Result<Void> {
        CHECK_RESULT(target, components_.targetMap.getByChainId(payload.vChainId));
        auto maxCount = payload.chunkIdRange.maxNumChunkIdsToProcess;
        CHECK_RESULT(metas, target->storageTarget->queryChunksByTimestamp(payload.timestampRange.value(), maxCount));
        listResult.moreChunksInRange = metas.size() == maxCount;
        listResult.chunkMetaVec = std::move(metas);
        guard.succ();
        return Void{};
      }();

      listResult.statusCode = result;
      if (UNLIKELY(result.hasError())) {
        guard.reportWithCode(result.error().code());
      }
      continue;
    } else {
      auto &pair = chunkIdRangesMap[payload.vChainId];
      auto chunkIdRange = payload.chunkIdRange;
      if (chunkIdRange.maxNumChunkIdsToProcess < UINT32_MAX) {
        ++chunkIdRange.maxNumChunkIdsToProcess;
      }
      pair.first.push_back(chunkIdRange);
      pair.second.push_back(idx);
    }
  }

  for (auto &[vChainId, pair] : chunkIdRangesMap) {
    auto &[ranges, indices] = pair;
    auto guard = storageListChunksRecoder.record();

    auto targetResult = components_.targetMap.getByChainId(vChainId);
    if (UNLIKELY(targetResult.hasError())) {
      guard.reportWithCode(targetResult.error().code());
      CO_RETURN_ERROR(targetResult);
    }
    auto target = std::move(*targetResult);

    auto queryResult = target->storageTarget->batchQueryChunks(ranges);
    if (UNLIKELY(queryResult.hasError())) {
      guard.reportWithCode(queryResult.error().code());
      for (auto idx : indices) {
        rsp.results[idx] = makeError(queryResult.error());
      }
    } else {
      guard.succ();
      auto vec = std::move(*queryResult);
      for (auto [i, idx] : folly::enumerate(indices)) {
        auto &result = rsp.results[idx];
        result.statusCode = Void{};

        auto &outVec = result.chunkMetaVec;
        outVec.reserve(vec[i].size());

        for (auto &[chunkId, metadata] : vec[i]) {
          if (outVec.size() >= req.payloads[idx].chunkIdRange.maxNumChunkIdsToProcess) {
            result.moreChunksInRange = true;
            break;
          }

          outVec.emplace_back(ChunkMeta::from(chunkId, metadata));
        }
      }
    }
  }

  co_return rsp;
}

CoTryTask<MergeQueryChunksRsp> StorageOperator::mergeQueryChunks(ServiceRequestContext &,
                                                                 const MergeQueryChunksReq &req) {
  CO_RETURN_ON_ERROR(validateMergeQueryChunkRange(req.chunkIdRange));

  robin_hood::unordered_set<ChainId> chainIds;
  for (const auto &vChainId : req.vChainIds) {
    if (!chainIds.insert(vChainId.chainId).second) {
      co_return makeError(StatusCode::kInvalidArg, "mergeQueryChunks requires distinct chain IDs");
    }
  }

  // Keep every source on the same routing snapshot through the engine query.
  const auto snapshot = components_.targetMap.snapshot();
  std::vector<ChunkEngine::MergeQuerySource> sources;
  robin_hood::unordered_map<PrefixId, ChainId> prefixToChain;
  sources.reserve(req.vChainIds.size());
  const auto &engines = components_.storageTargets.engines();
  for (const auto &vChainId : req.vChainIds) {
    auto result = components_.targetMap.getByChainId(snapshot, vChainId);
    CO_RETURN_ON_ERROR(result);
    auto target = *result;
    if (target->diskIndex >= engines.size()) {
      co_return makeError(StorageCode::kTargetOffline, "mergeQueryChunks target engine is unavailable");
    }
    const auto prefixId = target->prefixId;
    if (!prefixToChain.emplace(prefixId, vChainId.chainId).second) {
      co_return makeError(StorageClientCode::kRoutingError,
                          "mergeQueryChunks chains resolve to the same engine prefix");
    }
    sources.push_back({*engines[target->diskIndex], prefixId});
  }

  auto result = ChunkEngine::mergeQueryChunks(sources, req.chunkIdRange);
  CO_RETURN_ON_ERROR(result);
  MergeQueryChunksRsp rsp;
  rsp.chunks.reserve(result->size());
  for (auto &chunk : *result) {
    auto chain = prefixToChain.find(chunk.prefixId);
    if (chain == prefixToChain.end()) {
      co_return makeError(StatusCode::kDataCorruption, "mergeQueryChunks returned an unknown engine prefix");
    }
    rsp.chunks.push_back({chain->second, ChunkMeta::from(chunk.chunkId, chunk.metadata)});
  }
  co_return rsp;
}

CoTryTask<BatchCopyRsp> StorageOperator::batchCopy(ServiceRequestContext &requestCtx,
                                                   const BatchCopyReq &req,
                                                   const net::TransportPtr &tr) {
  XLOGF(DBG3, "Copy request {} with {} ops", fmt::ptr(&req), req.payloads.size());

  BatchCopyRsp rsp;
  rsp.results.reserve(req.payloads.size());

  auto channelLocked = false;
  for (const auto &payload : req.payloads) {
    if (channelLocked) {
      rsp.results.push_back(IOResult{StorageCode::kChannelIsLocked});
    } else {
      auto result = co_await doCopy(requestCtx, payload, tr, req.userInfo, req.featureFlags);
      if (!result.lengthInfo && result.lengthInfo.error().code() == StorageCode::kChannelIsLocked) {
        channelLocked = true;
      }
      rsp.results.push_back(std::move(result));
    }
  }

  co_return rsp;
}

CoTask<IOResult> StorageOperator::doCopy(ServiceRequestContext &rpcCtx,
                                         const CopyIO &copyIO,
                                         const net::TransportPtr &tr,
                                         flat::UserInfo userInfo,
                                         uint32_t featureFlags) {
  auto requestCtx = withOperationTag(rpcCtx, copyIO.tag, copyIO.retryCount);
  auto recordGuard = storageDoCopyRecorder.record();
  XLOGF(DBG1,
        "Received copy request {} with tag {} to chunk {} on {}",
        fmt::ptr(&copyIO),
        copyIO.tag,
        copyIO.key.chunkId,
        copyIO.key.vChainId);

  uint32_t length = 0;
  for (auto &chunk : copyIO.sourceChunks) {
    length += chunk.length;
  }
  if (!length || length > copyIO.chunkSize) {
    recordGuard.reportWithCode(StorageClientCode::kInvalidArg);
    co_return IOResult(makeError(StorageClientCode::kInvalidArg));
  }

  // get target for copy from client
  auto targetResult = FAULT_INJECTION_POINT(requestCtx.debugFlags.injectServerError(),
                                            makeError(StorageCode::kChainVersionMismatch),
                                            components_.targetMap.getByChainId(copyIO.key.vChainId));
  if (UNLIKELY(!targetResult)) {
    recordGuard.reportWithCode(targetResult.error().code());
    co_return IOResult(makeError(std::move(targetResult.error())));
  }
  auto target = std::move(*targetResult);

  UpdateIO updateIO{0,
                    length,
                    copyIO.chunkSize,
                    copyIO.key,
                    {} /* rdmabuf */,
                    ChunkVer(0) /* updateVer */,
                    UpdateType::WRITE,
                    ChecksumInfo{ChecksumType::NONE, 0}};
  UpdateReq updateReq{updateIO, {}, copyIO.tag, copyIO.retryCount, userInfo, featureFlags};
  updateReq.options.fromClient = true;
  applyHeadDeduplicationPolicy(updateReq, *target);

  auto result =
      co_await components_.reliableUpdate.update(requestCtx,
                                                 updateReq,
                                                 tr,
                                                 target,
                                                 std::span(copyIO.sourceChunks.begin(), copyIO.sourceChunks.end()));
  if (LIKELY(bool(result.lengthInfo))) {
    XLOGF_IF(DFATAL,
             *result.lengthInfo != length,
             "Length info in response {} not equal to copy size in request {}, result {}, copy {}",
             *result.lengthInfo,
             length,
             result,
             copyIO);
    storageCopyBytes.addSample(*result.lengthInfo);
    storageTotalWriteBytes.addSample(*result.lengthInfo);
    recordGuard.succ();
  } else {
    recordGuard.reportWithCode(result.lengthInfo.error().code());
  }

  XLOGF(DBG1,
        "Processed copy request {} with tag {} to chunk {} on {}, result: {}",
        fmt::ptr(&copyIO),
        copyIO.tag,
        copyIO.key.chunkId,
        copyIO.key.vChainId,
        result);
  co_return result;
}

}  // namespace hf3fs::storage
