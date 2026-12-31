#include <folly/container/F14Map.h>

#include "ClientRequestContext.h"
#include "OperationResultStats.h"
#include "StorageClient.h"
#include "StorageClientMetrics.h"
#include "common/logging/LogHelper.h"

namespace hf3fs::storage::client {

/* Helper functions for operations */

template <OpType Op>
std::vector<Op *> createVectorOfPtrsFromOps(std::span<Op> ops) {
  std::vector<Op *> ptrs;
  ptrs.reserve(ops.size());

  for (auto &op : ops) {
    ptrs.push_back(&op);
  }

  return ptrs;
}

template <OpType Op>
void setErrorCodeOfOps(const std::vector<Op *> &ops, Status status) {
  for (auto op : ops) {
    op->setErrorCode(status);
  }
}

template <OpType Op>
void setErrorCodeOfOps(const std::span<Op> &ops, Status status) {
  for (auto &op : ops) {
    op.setErrorCode(status);
  }
}

template <OpType Op>
void collectFailedOps(const std::vector<Op *> &ops, std::vector<Op *> &failedOps, ClientRequestContext &requestCtx) {
  OperationResultStats resultStats(OperationResultStats::Collector::kStorage);
  // Details are batched per level: one log call per level instead of one per operation.
  folly::F14FastMap<OperationLogLevel, std::string> detailLogs;
  // Storage summaries preserve the highest selected detail level after per-kind limits.
  OperationLogLevel maxLogLevel = OperationLogLevel::kDebug5;
  for (size_t opIndex = 0; opIndex < ops.size(); opIndex++) {
    const auto &op = ops[opIndex];
    const auto code = op->statusCode();
    const auto resultKind = resultStats.classifyAndRecord(code);
    const auto logLevel = selectDetailLogLevel(resultKind, resultStats);
    if (STORAGE_DETAIL_LOG_ENABLED(logLevel)) {
      auto &details = detailLogs[logLevel];
      if (!details.empty()) {
        details.push_back('\n');
      }
      fmt::format_to(std::back_inserter(details),
                     "#{}/{} {} {} operation {} with id {}, "
                     "{}, user: {}/{}, usercall: #{}, status: {}{}",
                     opIndex + 1,
                     ops.size(),
                     op->failure() ? "Failed" : "Done",
                     nameof::nameof_short_type<Op>(),
                     fmt::ptr(op),
                     op->requestId,
                     op->logContext(),
                     requestCtx.userInfo.uid,
                     requestCtx.userInfo.gid,
                     requestCtx.userCallId,
                     op->status(),
                     op->callerInfo.empty() ? std::string() : fmt::format(", caller: {}", op->callerInfo));
    }
    maxLogLevel = std::max(maxLogLevel, logLevel);
    if (op->failure()) {
      failedOps.push_back(op);
    }
  }

  for (const auto &[level, details] : detailLogs) {
    STORAGE_LOG(level, details);
  }

  if (requestCtx.retryCount > 0 && !failedOps.empty()) {
    // The summary is only as severe as the failures it summarizes.
    STORAGE_LOGF(maxLogLevel,
                 "Finally collected {}/{} failed {} operations {} issued by user {}/{}, usercall: #{}",
                 failedOps.size(),
                 ops.size(),
                 nameof::nameof_short_type<Op>(),
                 fmt::ptr(&ops),
                 requestCtx.userInfo.uid,
                 requestCtx.userInfo.gid,
                 requestCtx.userCallId);
  }
  num_completed_ops.addSample(ops.size(), requestCtx.requestTagSet);
  num_completed_ops_per_user.addSample(ops.size(), requestCtx.userTagSet);
}

template <OpType Op>
void reportNumRetriedOps(const std::vector<Op *> &ops, ClientRequestContext &requestCtx) {
  constexpr auto kMetricStatusCodeTag = monitor::TagKey::kStatusCode;
  std::unordered_map<status_code_t, uint32_t> errorCodeCount;

  for (auto op : ops) {
    if (op->failure()) {
      errorCodeCount[op->statusCode()]++;
    }
  }

  for (const auto &[error, count] : errorCodeCount) {
    auto errorCodeTagSet =
        requestCtx.requestTagSet.newTagSet(kMetricStatusCodeTag, std::string(StatusCode::toString(error)));
    auto errorCodeUserTagSet =
        requestCtx.userTagSet.newTagSet(kMetricStatusCodeTag, std::string(StatusCode::toString(error)));
    num_retried_ops.addSample(count, errorCodeTagSet);
    num_retried_ops_per_user.addSample(count, errorCodeUserTagSet);
  }
}

template <OpType Op>
void reportNumFailedOps(std::vector<Op *> &failedOps, ClientRequestContext &requestCtx) {
  for (auto op : failedOps) {
    XLOGF_IF(DFATAL,
             op->routingTarget.channel.id != ChannelId{0},
             "Found {} assigned to failed operation {} {} not released, user: {}/{}, usercall: #{}",
             op->routingTarget.channel,
             nameof::nameof_short_type<Op>(),
             fmt::ptr(op),
             requestCtx.userInfo.uid,
             requestCtx.userInfo.gid,
             requestCtx.userCallId);
  }

  constexpr auto kMetricStatusCodeTag = monitor::TagKey::kStatusCode;
  std::unordered_map<status_code_t, uint32_t> failedCount;

  for (auto op : failedOps) {
    if (op->failure()) {
      failedCount[op->statusCode()]++;
    }
  }

  for (const auto &[error, count] : failedCount) {
    auto tagSet = requestCtx.requestTagSet.newTagSet(kMetricStatusCodeTag, std::string(StatusCode::toString(error)));
    auto userTagSet = requestCtx.userTagSet.newTagSet(kMetricStatusCodeTag, std::string(StatusCode::toString(error)));
    num_failed_ops.addSample(count, tagSet);
    num_failed_ops_per_user.addSample(count, userTagSet);
  }
}

template <OpType Op>
void releaseChannelsForOp(UpdateChannelAllocator &chanAllocator, Op *op) {
  auto chanBatch = chanAllocator.batch();
  op->releaseChannel(chanBatch);
}

template <OpType Op>
void releaseChannelsForOps(UpdateChannelAllocator &chanAllocator, const std::vector<Op *> &ops) {
  auto chanBatch = chanAllocator.batch();
  for (auto &op : ops) {
    op->releaseChannel(chanBatch);
  }
}

template <OpType Op>
bool allocateChannelsForOps(UpdateChannelAllocator &chanAllocator, const std::vector<Op *> &ops, bool reallocate) {
  auto chanBatch = chanAllocator.batch();

  for (auto &op : ops) {
    op->allocateChannel(chanBatch, reallocate);
  }

  // On failure, retried ops keep their channels: the storage service needs them to recognize the retry.
  if (!chanBatch.commit()) {
    return false;
  }

  XLOGF(DBG7,
        "Allocated new channel ids to {} {} ops, first op {} assigned to {}",
        ops.size(),
        nameof::nameof_short_type<Op>(),
        fmt::ptr(ops.front()),
        ops.front()->routingTarget.channel);

  return true;
}

}  // namespace hf3fs::storage::client
