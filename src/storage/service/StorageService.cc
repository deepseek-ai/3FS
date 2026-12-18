#include "storage/service/StorageService.h"

#include <algorithm>

#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"

namespace hf3fs::storage {
namespace {

monitor::LatencyRecorder readQueueLatency{"storage.read.queue_latency"};
monitor::LatencyRecorder updateQueueLatency{"storage.update.queue_latency"};
monitor::LatencyRecorder defaultQueueLatency{"storage.default.queue_latency"};

// Top-level per-RPC operation recorders. recordErrorCode=true so that failed requests are
// broken down by their returned status code.
monitor::OperationRecorder storageReqReadRecoder{"storage.req_read", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqReadMetaOnlyRecoder{"storage.req_read_meta_only",
                                                         std::nullopt,
                                                         /*recordErrorCode=*/true};
// Per-priority breakdown of data reads (see UserQosLimiter), recorded only when user QoS
// is enabled for reads. Meta-only reads keep their dedicated recorder above.
monitor::OperationRecorder storageReqReadHighPrioRecoder{"storage.req_read_high_priority",
                                                         std::nullopt,
                                                         /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqReadMediumPrioRecoder{"storage.req_read_medium_priority",
                                                           std::nullopt,
                                                           /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqReadLowPrioRecoder{"storage.req_read_low_priority",
                                                        std::nullopt,
                                                        /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqWriteRecoder{"storage.req_write", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqUpdateRecoder{"storage.req_update", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqQueryLastChunkRecorder{"storage.req_query_last_chunk",
                                                            std::nullopt,
                                                            /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqTruncateChunksRecorder{"storage.req_truncate_chunks",
                                                            std::nullopt,
                                                            /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqRemoveChunksRecorder{"storage.req_remove_chunks_rpc",
                                                          std::nullopt,
                                                          /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqSyncStartRecorder{"storage.req_sync_start",
                                                       std::nullopt,
                                                       /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqSyncDoneRecorder{"storage.req_sync_done", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqSyncScanRecorder{"storage.req_sync_scan", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqSpaceInfoRecorder{"storage.req_space_info",
                                                       std::nullopt,
                                                       /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqCreateTargetRecorder{"storage.req_create_target",
                                                          std::nullopt,
                                                          /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqOfflineTargetRecorder{"storage.req_offline_target",
                                                           std::nullopt,
                                                           /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqRemoveTargetRecorder{"storage.req_remove_target",
                                                          std::nullopt,
                                                          /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqQueryTargetsRecorder{"storage.req_query_targets",
                                                          std::nullopt,
                                                          /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqEnableTargetRecorder{"storage.req_enable_target",
                                                          std::nullopt,
                                                          /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqChunkEngineUsageRecorder{"storage.req_chunk_engine_usage",
                                                              std::nullopt,
                                                              /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqQueryChunkRecorder{"storage.req_query_chunk",
                                                        std::nullopt,
                                                        /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqGetAllChunkMetadataRecorder{"storage.req_get_all_chunk_metadata",
                                                                 std::nullopt,
                                                                 /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqListChunksRecorder{"storage.req_list_chunks",
                                                        std::nullopt,
                                                        /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqMergeQueryChunksRecorder{"storage.req_merge_query_chunks",
                                                              std::nullopt,
                                                              /*recordErrorCode=*/true};
monitor::OperationRecorder storageReqBatchCopyRecorder{"storage.req_batch_copy",
                                                       std::nullopt,
                                                       /*recordErrorCode=*/true};

template <typename T>
status_code_t resultCode(const Result<T> &result) {
  return result.hasError() ? result.error().code() : StatusCode::kOK;
}

// Shared authorization/audit flow for target-management RPCs (createTarget, offlineTarget,
// removeTarget, enableTarget): validate the caller first, then run the mutation, then report the
// outcome to the request recorder and the audit log exactly once. The recorder is reported on the
// denial path too, so rejected requests are still visible under the RPC's error-code breakdown.
template <typename Req, typename Rsp>
CoTryTask<Rsp> runAdminOperation(StorageOperator &storageOperator,
                                 CoTask<Result<Rsp>> mutation,
                                 std::string_view operation,
                                 const Req &req,
                                 serde::CallContext &ctx,
                                 monitor::OperationRecorder::Guard &recordGuard) {
  auto identity = co_await storageOperator.validateAdmin(req.userInfo, ctx);
  if (identity.hasError()) {
    recordGuard.reportWithCode(identity.error().code());
    XLOGF(WARN,
          "Storage admin {} denied: target {}, peer {}, error {}",
          operation,
          req.targetId,
          ctx.peer(),
          identity.error());
    co_return makeError(std::move(identity.error()));
  }
  auto result = co_await std::move(mutation);
  recordGuard.reportWithCode(resultCode(result));
  XLOGF(INFO,
        "Storage admin {}: {}, target {}, peer {}, status {}",
        operation,
        identity->describe(),
        req.targetId,
        ctx.peer(),
        resultCode(result));
  co_return result;
}

}  // namespace

void StorageService::reportReadQueueLatency(serde::CallContext &ctx) {
  if (ctx.packet().timestamp) {
    readQueueLatency.addSample(ctx.packet().timestamp->queueLatency());
  }
}

void StorageService::reportUpdateQueueLatency(serde::CallContext &ctx) {
  if (ctx.packet().timestamp) {
    updateQueueLatency.addSample(ctx.packet().timestamp->queueLatency());
  }
}

void StorageService::reportDefaultQueueLatency(serde::CallContext &ctx) {
  if (ctx.packet().timestamp) {
    defaultQueueLatency.addSample(ctx.packet().timestamp->queueLatency());
  }
}

CoTryTask<BatchReadRsp> StorageService::batchRead(serde::CallContext &ctx, const BatchReadReq &req) {
  reportReadQueueLatency(ctx);

  if (UNLIKELY(req.payloads.empty())) {
    co_return BatchReadRsp{.tag = req.tag};
  }

  auto tags = monitor::instanceTagSet(std::to_string(req.userInfo.uid));
  if (req.retryCount) {
    tags.addTag(monitor::TagKey::kTag, "retry");
  }
  auto recordGuard = storageReqReadRecoder.record(tags);

  // A pure metadata read does not transmit any chunk data back to the client via RDMA write.
  // A read transmits data through RDMA write only when the client provides a valid rdmabuf. If
  // none of the payloads provide an rdmabuf, this request only reads metadata, so we record its
  // QPS and latency separately.
  const bool metaOnlyRead =
      !req.rdmaPull.valid() && std::none_of(req.payloads.begin(), req.payloads.end(), [](const ReadIO &payload) {
        return payload.rdmabuf.valid();
      });

  // Secondary breakdown recorder: meta-only reads keep their dedicated recorder; data reads
  // are broken down by the user's QoS priority class when user QoS is enabled for reads.
  monitor::OperationRecorder *breakdownRecorder = nullptr;
  if (metaOnlyRead) {
    breakdownRecorder = &storageReqReadMetaOnlyRecoder;
  } else if (storageOperator_.readUserQosEnabled()) {
    switch (storageOperator_.classifyUserQosPriority(req.userInfo.uid.toUnderType())) {
      case UserQosLimiter::Priority::kHigh:
        breakdownRecorder = &storageReqReadHighPrioRecoder;
        break;
      case UserQosLimiter::Priority::kMedium:
        breakdownRecorder = &storageReqReadMediumPrioRecoder;
        break;
      case UserQosLimiter::Priority::kLow:
        breakdownRecorder = &storageReqReadLowPrioRecoder;
        break;
    }
  }
  auto breakdownRecordGuard = breakdownRecorder ? std::optional{breakdownRecorder->record(tags)} : std::nullopt;

  auto result = co_await storageOperator_.batchRead(req, ctx);
  auto code = resultCode(result);
  recordGuard.reportWithCode(code);
  if (breakdownRecordGuard) {
    breakdownRecordGuard->reportWithCode(code);
  }
  co_return result;
}

CoTryTask<WriteRsp> StorageService::write(serde::CallContext &ctx, const WriteReq &req) {
  reportUpdateQueueLatency(ctx);
  auto recordGuard = storageReqWriteRecoder.record(monitor::instanceTagSet(std::to_string(req.userInfo.uid)));
  ServiceRequestContext requestCtx{"write", req.tag, req.retryCount, req.userInfo, req.debugFlags, &ctx};
  auto result = co_await storageOperator_.write(requestCtx, req, ctx.transport());
  if (LIKELY(result.hasValue())) {
    auto &rsp = *result;
    if (UNLIKELY(req.payload.next && !rsp.result.next)) {
      auto msg = fmt::format("result length mismatch! req {}, rsp {}", req, rsp);
      XLOG(DFATAL, msg);
      recordGuard.reportWithCode(StatusCode::kFoundBug);
      co_return makeError(StatusCode::kFoundBug, std::move(msg));
    }
    XLOGF_IF(DFATAL,
             !list_all_same(rsp.result, [](auto &r) { return r.lengthInfo.hasError(); }),
             "results should be all success or all failure: {}, {}",
             req,
             rsp.result);
  }
  auto code = resultCode(result);
  if (LIKELY(code == StatusCode::kOK)) {
    // A client write returns per-payload results; surface the first real batch error
    // (kAbortedByBatch only marks the siblings of the failure) on the request recorder.
    if (const auto *error = findBatchError(result.value().result); UNLIKELY(error != nullptr)) {
      code = error->code();
    }
  }
  recordGuard.reportWithCode(code);
  co_return result;
}

CoTryTask<UpdateRsp> StorageService::update(serde::CallContext &ctx, const UpdateReq &req) {
  reportUpdateQueueLatency(ctx);
  const auto uid = req.options.fromResyncWorker ? kResyncWorkerUid : req.userInfo.uid;
  auto recordGuard = storageReqUpdateRecoder.record(monitor::instanceTagSet(std::to_string(uid)));
  ServiceRequestContext requestCtx{"update", req.tag, req.retryCount, req.userInfo, req.debugFlags, &ctx};
  auto result = co_await storageOperator_.update(requestCtx, req, ctx.transport());
  if (UNLIKELY(!result)) {
    auto &error = result.error();
    recordGuard.reportWithCode(error.code());
    if (error.code() == StorageClientCode::kRoutingVersionMismatch && error.hasPayload()) {
      // This node runs a newer version of the chain: send its routing for the predecessor to follow.
      if (const auto *routing = error.payload<std::shared_ptr<const ChainRouting>>(); routing && *routing) {
        UpdateRsp rsp;
        rsp.tag = req.tag;
        rsp.chainRouting = *routing;
        rsp.result = list_make_error(req.payload, makeError(std::move(error)));
        co_return rsp;
      }
    }
    co_return result;
  }
  if (UNLIKELY(req.payload.next && !result->result.next)) {
    auto msg = fmt::format("result length mismatch! req {}, rsp {}", req, *result);
    XLOG(DFATAL, msg);
    recordGuard.reportWithCode(StatusCode::kFoundBug);
    co_return makeError(StatusCode::kFoundBug, std::move(msg));
  }
  recordGuard.succ();
  co_return result;
}

CoTryTask<QueryLastChunkRsp> StorageService::queryLastChunk(serde::CallContext &ctx, const QueryLastChunkReq &req) {
  reportDefaultQueueLatency(ctx);
  if (UNLIKELY(req.payloads.empty())) co_return QueryLastChunkRsp{};
  auto recordGuard = storageReqQueryLastChunkRecorder.record();
  ServiceRequestContext requestCtx{"queryLastChunk", req.tag, req.retryCount, req.userInfo, req.debugFlags, &ctx};
  auto result = co_await storageOperator_.queryLastChunk(requestCtx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<TruncateChunksRsp> StorageService::truncateChunks(serde::CallContext &ctx, const TruncateChunksReq &req) {
  reportDefaultQueueLatency(ctx);
  if (UNLIKELY(req.payloads.empty())) co_return TruncateChunksRsp{};
  auto recordGuard = storageReqTruncateChunksRecorder.record();
  ServiceRequestContext requestCtx{"truncateChunks",
                                   req.payloads.front().tag,
                                   req.payloads.front().retryCount,
                                   req.userInfo,
                                   req.debugFlags,
                                   &ctx};
  auto result = co_await storageOperator_.truncateChunks(requestCtx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<RemoveChunksRsp> StorageService::removeChunks(serde::CallContext &ctx, const RemoveChunksReq &req) {
  reportDefaultQueueLatency(ctx);
  if (UNLIKELY(req.payloads.empty())) co_return RemoveChunksRsp{};
  auto recordGuard = storageReqRemoveChunksRecorder.record();
  ServiceRequestContext requestCtx{"removeChunks",
                                   req.payloads.front().tag,
                                   req.payloads.front().retryCount,
                                   req.userInfo,
                                   req.debugFlags,
                                   &ctx};
  auto result = co_await storageOperator_.removeChunks(requestCtx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<TargetSyncInfo> StorageService::syncStart(serde::CallContext &ctx, const SyncStartReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqSyncStartRecorder.record();
  auto result = co_await storageOperator_.syncStart(ctx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<SyncChunkPage> StorageService::syncScan(serde::CallContext &ctx, const SyncScanReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqSyncScanRecorder.record();
  auto result = co_await storageOperator_.syncScan(ctx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<SyncDoneRsp> StorageService::syncDone(serde::CallContext &ctx, const SyncDoneReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqSyncDoneRecorder.record();
  auto result = co_await storageOperator_.syncDone(req, &ctx);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<SpaceInfoRsp> StorageService::spaceInfo(serde::CallContext &ctx, const SpaceInfoReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqSpaceInfoRecorder.record();
  auto result = co_await storageOperator_.spaceInfo(req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<CreateTargetRsp> StorageService::createTarget(serde::CallContext &ctx, const CreateTargetReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqCreateTargetRecorder.record();
  co_return co_await runAdminOperation(storageOperator_,
                                       storageOperator_.createTarget(req),
                                       "createTarget",
                                       req,
                                       ctx,
                                       recordGuard);
}

CoTryTask<OfflineTargetRsp> StorageService::offlineTarget(serde::CallContext &ctx, const OfflineTargetReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqOfflineTargetRecorder.record();
  co_return co_await runAdminOperation(storageOperator_,
                                       storageOperator_.offlineTarget(req, &ctx),
                                       "offlineTarget",
                                       req,
                                       ctx,
                                       recordGuard);
}

CoTryTask<RemoveTargetRsp> StorageService::removeTarget(serde::CallContext &ctx, const RemoveTargetReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqRemoveTargetRecorder.record();
  co_return co_await runAdminOperation(storageOperator_,
                                       storageOperator_.removeTarget(req),
                                       "removeTarget",
                                       req,
                                       ctx,
                                       recordGuard);
}

CoTryTask<QueryTargetsRsp> StorageService::queryTargets(serde::CallContext &ctx, const QueryTargetsReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqQueryTargetsRecorder.record();
  auto result = co_await storageOperator_.queryTargets(req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<EnableTargetRsp> StorageService::enableTarget(serde::CallContext &ctx, const EnableTargetReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqEnableTargetRecorder.record();
  co_return co_await runAdminOperation(storageOperator_,
                                       storageOperator_.enableTarget(req),
                                       "enableTarget",
                                       req,
                                       ctx,
                                       recordGuard);
}

CoTryTask<ChunkEngineUsageRsp> StorageService::chunkEngineUsage(serde::CallContext &ctx,
                                                                const ChunkEngineUsageReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqChunkEngineUsageRecorder.record();
  auto result = co_await storageOperator_.chunkEngineUsage(req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<QueryChunkRsp> StorageService::queryChunk(serde::CallContext &ctx, const QueryChunkReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqQueryChunkRecorder.record();
  auto result = co_await storageOperator_.queryChunk(req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<GetAllChunkMetadataRsp> StorageService::getAllChunkMetadata(serde::CallContext &ctx,
                                                                      const GetAllChunkMetadataReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqGetAllChunkMetadataRecorder.record();
  auto result = co_await storageOperator_.getAllChunkMetadata(req, &ctx);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<ListChunksRsp> StorageService::listChunks(serde::CallContext &ctx, const ListChunksReq &req) {
  reportDefaultQueueLatency(ctx);
  if (UNLIKELY(req.payloads.empty())) co_return ListChunksRsp{};
  auto recordGuard = storageReqListChunksRecorder.record();
  ServiceRequestContext requestCtx{"listchunks", req.tag, req.retryCount, req.userInfo, req.debugFlags, &ctx};
  auto result = co_await storageOperator_.listChunks(requestCtx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<MergeQueryChunksRsp> StorageService::mergeQueryChunks(serde::CallContext &ctx,
                                                                const MergeQueryChunksReq &req) {
  reportDefaultQueueLatency(ctx);
  auto recordGuard = storageReqMergeQueryChunksRecorder.record();
  ServiceRequestContext requestCtx{"mergeQueryChunks", req.tag, req.retryCount, req.userInfo, req.debugFlags, &ctx};
  auto result = co_await storageOperator_.mergeQueryChunks(requestCtx, req);
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

CoTryTask<BatchCopyRsp> StorageService::batchCopy(serde::CallContext &ctx, const BatchCopyReq &req) {
  reportDefaultQueueLatency(ctx);
  if (UNLIKELY(req.payloads.empty())) co_return BatchCopyRsp{};
  auto recordGuard = storageReqBatchCopyRecorder.record();
  ServiceRequestContext requestCtx{"batchCopy",
                                   req.payloads.front().tag,
                                   req.payloads.front().retryCount,
                                   req.userInfo,
                                   req.debugFlags,
                                   &ctx};
  auto result = co_await storageOperator_.batchCopy(requestCtx, req, ctx.transport());
  recordGuard.reportWithCode(resultCode(result));
  co_return result;
}

}  // namespace hf3fs::storage
