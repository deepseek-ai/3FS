#include "StorageClientImpl.h"

#include <atomic>
#include <boost/core/ignore_unused.hpp>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/symbolizer/Symbolizer.h>
#include <folly/hash/Hash.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <random>
#include <unistd.h>

#include "client/storage/ClientRequestContext.h"
#include "client/storage/MergeQueryChunks.h"
#include "client/storage/StorageClientHelper.h"
#include "client/storage/StorageClientMetrics.h"
#include "client/storage/TargetSelection.h"
#include "common/logging/LogHelper.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "common/utils/Nameof.hpp"
#include "common/utils/RequestInfo.h"
#include "common/utils/Result.h"
#include "common/utils/SemaphoreGuard.h"
#include "common/utils/StringUtils.h"
#include "fbs/storage/Common.h"
#include "gdr/CudaContext.h"

namespace hf3fs::storage::client {

/* Helper functions to get and check routing info */

static inline Result<hf3fs::flat::ChainInfo> getChainInfo(
    const std::shared_ptr<hf3fs::client::RoutingInfo const> &routingInfo,
    hf3fs::flat::ChainId chainId) {
  auto chainInfo = routingInfo->getChain(chainId);

  if (!chainInfo) {
    XLOGF(ERR,
          "Cannot find chain info with id {}, routing version {}",
          chainId,
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  if (chainInfo->chainId != chainId) {
    XLOGF(ERR,
          "Unexpected chain id {}, expected value {}, routing version {}",
          chainInfo->chainId,
          chainId,
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  return *chainInfo;
}

static inline Result<hf3fs::flat::NodeInfo> getNodeInfo(const hf3fs::client::RoutingInfo *routingInfo,
                                                        hf3fs::flat::NodeId nodeId) {
  auto nodeInfo = routingInfo->getNode(nodeId);

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot find node info with id {}, routing version {}", nodeId, routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  if (nodeInfo->app.nodeId != nodeId) {
    XLOGF(ERR,
          "Unexpected node id {}, expected value {}, routing version {}",
          nodeInfo->app.nodeId,
          nodeId,
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  if (nodeInfo->type != hf3fs::flat::NodeType::STORAGE) {
    XLOGF(ERR,
          "Unexpected node type {} for node with id {}, routing version {}",
          toStringView(nodeInfo->type),
          nodeId,
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  return *nodeInfo;
}

static inline Result<hf3fs::flat::NodeInfo> getNodeInfo(
    const std::shared_ptr<hf3fs::client::RoutingInfo const> &routingInfo,
    hf3fs::flat::NodeId nodeId) {
  return getNodeInfo(routingInfo.get(), nodeId);
}

static inline Result<hf3fs::flat::TargetInfo> getTargetInfo(
    const std::shared_ptr<hf3fs::client::RoutingInfo const> &routingInfo,
    hf3fs::flat::TargetId targetId,
    bool ignoreTargetState = false) {
  auto targetInfo = routingInfo->getTarget(targetId);

  if (!targetInfo) {
    XLOGF(ERR,
          "Cannot find target info with id {}, routing version {}",
          targetId,
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  if (targetInfo->targetId != targetId) {
    XLOGF(ERR,
          "Unexpected target id {}, expected value {}, routing version {}",
          targetInfo->targetId,
          targetId,
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kRoutingError);
  }

  if (!targetInfo->nodeId) {
    XLOGF(ERR,
          "Host node id of target {} is unknown, routing version {}: {}",
          targetId,
          routingInfo->raw()->routingInfoVersion,
          *targetInfo);
    return makeError(StorageClientCode::kRoutingError);
  }

  if (targetInfo->publicState != hf3fs::flat::PublicTargetState::SERVING && !ignoreTargetState) {
    XLOGF(ERR,
          "Unexpected target state {}, routing version {}",
          toStringView(targetInfo->publicState),
          routingInfo->raw()->routingInfoVersion);
    return makeError(StorageClientCode::kTargetUnavailable);
  }

  return *targetInfo;
}

template <UnaryPredicate<flat::NodeInfo> NodeSelector>
static Result<std::vector<SlimTargetInfo>> selectServingTargets(
    const std::shared_ptr<hf3fs::client::RoutingInfo const> &routingInfo,
    const hf3fs::flat::ChainInfo &chainInfo,
    const NodeSelector &nodeSelector) {
  std::vector<SlimTargetInfo> servingTargets;
  servingTargets.reserve(chainInfo.targets.size());

  for (const auto &target : chainInfo.targets) {
    XLOGF(DBG7,
          "Storage target {} on {}@{}, state: {}, routing version {}",
          target.targetId,
          chainInfo.chainId,
          chainInfo.chainVersion,
          toStringView(target.publicState),
          routingInfo->raw()->routingInfoVersion);

    if (target.publicState != hf3fs::flat::PublicTargetState::SERVING) {
      XLOGF(DBG5,
            "Found the first non-serving target {} on {}@{}, routing version {}: {}",
            target.targetId,
            chainInfo.chainId,
            chainInfo.chainVersion,
            routingInfo->raw()->routingInfoVersion,
            chainInfo);
      break;
    }

    auto targetInfo = getTargetInfo(routingInfo, target.targetId);
    if (!targetInfo) return makeError(targetInfo.error());

    auto nodeInfo = getNodeInfo(routingInfo, *targetInfo->nodeId);
    if (!nodeInfo) return makeError(nodeInfo.error());

    if (!nodeSelector(*nodeInfo)) {
      XLOGF(DBG5,
            "Target {} on {}@{} is skipped since its host {} is filtered out: {}",
            targetInfo->targetId,
            chainInfo.chainId,
            chainInfo.chainVersion,
            *targetInfo->nodeId,
            *nodeInfo);
      continue;
    }

    servingTargets.push_back({TargetId(targetInfo->targetId), NodeId(*targetInfo->nodeId)});
  }

  XLOGF_IF(DBG3,
           servingTargets.size() < chainInfo.targets.size(),
           "Number of reachable targets {} is less than {} targets on {}@{}, routing version {}: {}",
           servingTargets.size(),
           chainInfo.targets.size(),
           chainInfo.chainId,
           chainInfo.chainVersion,
           routingInfo->raw()->routingInfoVersion,
           chainInfo);
  return servingTargets;
}

template <OpType Op>
std::vector<Op *> StorageClientImpl::selectRoutingTargetForOps(ClientRequestContext &requestCtx,
                                                               const CompleteRoutingInfo *completeRoutingInfo,
                                                               const TargetSelectionSnapshot &options,
                                                               const std::vector<Op *> &ops) {
  if (completeRoutingInfo == nullptr) {
    XLOGF(ERR, "Unexpected: routing info is nullptr");
    setErrorCodeOfOps(ops, Status(StorageClientCode::kRoutingError));
    return {};
  }
  auto routingInfo = &completeRoutingInfo->routingInfo;

  XLOGF_IF(INFO,
           requestCtx.retryCount > 0,
           "Start to select routing targets for {} {} ops {} based on {}: "
           "bootstrapping? {}, {} nodes, {} chain tables, {} chains, {} targets",
           ops.size(),
           nameof::nameof_short_type<Op>(),
           fmt::ptr(&ops),
           routingInfo->raw()->routingInfoVersion,
           routingInfo->raw()->bootstrapping,
           routingInfo->raw()->nodes.size(),
           routingInfo->raw()->chainTables.size(),
           routingInfo->raw()->chains.size(),
           routingInfo->raw()->targets.size());

  auto &chains = completeRoutingInfo->slimRoutingInfo.chains;
  auto targetSelectionStrategy = TargetSelectionStrategy::create(options);
  const auto &trafficZone = options.trafficZone;
  auto selectNodeInTrafficZone = flat::selectNodeByTrafficZone(trafficZone);

  std::vector<Op *> targetedOps;
  targetedOps.reserve(ops.size());

  auto nowMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(UtcClock::now().time_since_epoch()).count());
  auto cooldownMs = static_cast<uint64_t>(requestCtx.clientConfig.retry().cooldown_secs_after_failure()) * 1000;

  for (size_t opIndex = 0; opIndex < ops.size(); opIndex++) {
    auto op = ops[opIndex];
    auto chainId = op->routingTarget.chainId;

    auto it = chains.find(chainId);
    if (UNLIKELY(it == chains.end())) {
      XLOGF(ERR,
            "Cannot find chain info with id {}, routing version {}",
            chainId,
            routingInfo->raw()->routingInfoVersion);
      op->setErrorCode(Status(StorageClientCode::kRoutingError));
      continue;
    }

    auto &slimChain = it->second;
    auto servingTargets = &slimChain.servingTargets;

    if (UNLIKELY(!trafficZone.empty())) {
      thread_local std::vector<SlimTargetInfo> filteredTargets;
      filteredTargets.clear();

      bool hasError = false;
      for (const auto &targetInfo : *servingTargets) {
        auto nodeInfo = getNodeInfo(routingInfo, targetInfo.nodeId);
        if (!nodeInfo) {
          hasError = true;
          continue;
        };

        if (!selectNodeInTrafficZone(*nodeInfo)) {
          XLOGF(DBG5,
                "Target {} on {}@{} is skipped since its host {} is filtered out: {}",
                targetInfo.targetId,
                slimChain.chainId,
                slimChain.version,
                targetInfo.nodeId,
                *nodeInfo);
          continue;
        }

        filteredTargets.push_back(targetInfo);
      }
      if (hasError) {
        op->setErrorCode(Status(StorageClientCode::kRoutingError));
        continue;
      }
      servingTargets = &filteredTargets;
    }

    if (targetSelectionStrategy->selectAnyTarget()) {
      thread_local std::vector<SlimTargetInfo> reachableTargets;
      reachableTargets.clear();

      // Track the cooldown target with the oldest most-recent failure, i.e. the least
      // recently failed target, as the best probe candidate when all targets are in
      // cooldown. Probe failures refresh lastFailTimeMs, so probing naturally rotates
      // across the chain's targets over time.
      const SlimTargetInfo *leastRecentlyFailedTarget = nullptr;
      uint64_t oldestLastFailTimeMs = std::numeric_limits<uint64_t>::max();

      for (const auto &targetInfo : *servingTargets) {
        const auto &[targetId, nodeId] = targetInfo;
        auto targetOnChain = std::make_tuple(targetId, slimChain.chainId, slimChain.version);

        // Skip the target if it is within the cooldown period after crossing the failure threshold
        auto stateIter = targetFailureState_.find(targetOnChain);
        uint64_t expiryTimeMs = 0;
        uint64_t lastFailTimeMs = 0;
        if (stateIter != targetFailureState_.end() && stateIter->second.cooldownStartTimeMs != 0) {
          expiryTimeMs = stateIter->second.cooldownStartTimeMs + cooldownMs;
          lastFailTimeMs = stateIter->second.lastFailTimeMs;
        }
        if (expiryTimeMs > nowMs) {
          WARNLOGF_IF(DBG5,
                      opIndex < 100,
                      "Target {} on {}@{} should be skipped if possible since its host {} cannot be reached",
                      targetId,
                      slimChain.chainId,
                      slimChain.version,
                      nodeId);
          if (lastFailTimeMs < oldestLastFailTimeMs) {
            oldestLastFailTimeMs = lastFailTimeMs;
            leastRecentlyFailedTarget = &targetInfo;
          }
        } else {
          reachableTargets.push_back({targetId, nodeId});
        }
      }

      // A fail-fast op should still make one real attempt per user request. On the initial
      // round, probe a cooldown target when every serving target is cooling down; after that
      // attempt fails, exclude cooldown targets so the retry round returns kChainUnavailable.
      if (!reachableTargets.empty() || (op->failFastIfChainUnavailable && requestCtx.retryCount > 0)) {
        WARNLOGF_IF(DBG5,
                    opIndex < 100 && reachableTargets.size() < servingTargets->size(),
                    "Found {}/{} reachable targets on the chain: {}",
                    reachableTargets.size(),
                    servingTargets->size(),
                    slimChain);
        servingTargets = &reachableTargets;
      } else if (leastRecentlyFailedTarget != nullptr) {
        // All serving targets are in cooldown: probe the least recently failed target (the one
        // with the oldest most-recent failure) instead of blindly rotating over all cooldown targets.
        WARNLOGF_IF(DBG5,
                    opIndex < 100,
                    "All serving targets on the chain in cooldown, probing least recently failed target {} "
                    "(last failure {}ms ago): {}",
                    leastRecentlyFailedTarget->targetId,
                    nowMs - oldestLastFailTimeMs,
                    slimChain);
        reachableTargets.push_back(*leastRecentlyFailedTarget);
        servingTargets = &reachableTargets;
      } else {
        WARNLOGF_IF(DBG5, opIndex < 100, "All serving targets on the chain not reachable: {}", slimChain);
      }
    }

    if (UNLIKELY(servingTargets->empty())) {
      WARNLOGF_IF(DBG5,
                  opIndex < 100,
                  "All targets on chain {}@{} not serving/reachable or not in traffic zone ({}): {}",
                  slimChain.chainId,
                  slimChain.version,
                  options.trafficZone,
                  slimChain);
      op->setErrorCode(Status(StorageClientCode::kChainUnavailable));
      continue;
    }

    // If the op has a preferred target, find it directly instead of using the strategy.
    if (op->preferredTargetId) {
      auto found = std::find_if(servingTargets->begin(), servingTargets->end(), [&](const SlimTargetInfo &t) {
        return t.targetId == *op->preferredTargetId;
      });
      if (found == servingTargets->end()) {
        XLOGF(WARN,
              "Preferred target {} not found in {}/{} serving targets on {}@{}: {}",
              *op->preferredTargetId,
              servingTargets->size(),
              slimChain.totalNumTargets,
              slimChain.chainId,
              slimChain.version,
              slimChain);
        op->setErrorCode(Status(StorageClientCode::kRoutingError));
        continue;
      }
      op->setRoutingTarget(slimChain.version, slimChain.routingInfoVer, *found);
    } else {
      auto selectedTarget = targetSelectionStrategy->selectTarget(slimChain.chainId, *servingTargets);

      if (UNLIKELY(!selectedTarget)) {
        XLOGF(WARN,
              "Unable to select a routing target from {}/{} serving targets on {}@{}, selection mode {}: {}",
              servingTargets->size(),
              slimChain.totalNumTargets,
              slimChain.chainId,
              slimChain.version,
              toStringView(options.mode),
              slimChain);
        op->setErrorCode(Status(selectedTarget.error()));
        continue;
      }

      op->setRoutingTarget(slimChain.version, slimChain.routingInfoVer, *selectedTarget);
    }
    XLOGF(DBG7,
          "Selected routing target for operation {} {}: {}",
          nameof::nameof_short_type<Op>(),
          fmt::ptr(op),
          op->routingTarget);

    targetedOps.push_back(op);
  }

  return targetedOps;
}

template <OpType Op>
bool isLatestRoutingInfo(std::shared_ptr<hf3fs::client::RoutingInfo const> currentRoutingInfo,
                         const std::vector<Op *> &ops) {
  for (const auto op : ops) {
    auto chainId = op->routingTarget.chainId;
    auto chainVer = op->routingTarget.chainVer;
    auto currentChainInfo = getChainInfo(currentRoutingInfo, hf3fs::flat::ChainId(chainId));
    if (!currentChainInfo || currentChainInfo->chainVersion != chainVer) return false;
  }
  return true;
}

static void reportTxMetrics(ClientRequestContext &requestCtx,
                            size_t totalNumChunks,
                            size_t totalDataLen,
                            const monitor::TagSet &rdmaTxTagSet,
                            size_t rdmaTxOps,
                            size_t rdmaTxBytes,
                            const monitor::TagSet &inlineTxTagSet,
                            size_t inlineTxOps,
                            size_t inlineTxBytes) {
  // Skip xmit types with no completed ops: zero-valued samples are no-ops for the counters and
  // only pollute the distributions, while each addSample pays a recorder hash map lookup.
  if (rdmaTxOps > 0) {
    ops_per_request.addSample(rdmaTxOps, rdmaTxTagSet);
    bytes_per_request.addSample(rdmaTxBytes, rdmaTxTagSet);
    num_completed_ops.addSample(rdmaTxOps, rdmaTxTagSet);
    data_payload_bytes.addSample(rdmaTxBytes, rdmaTxTagSet);
  }

  if (inlineTxOps > 0) {
    ops_per_request.addSample(inlineTxOps, inlineTxTagSet);
    bytes_per_request.addSample(inlineTxBytes, inlineTxTagSet);
    num_completed_ops.addSample(inlineTxOps, inlineTxTagSet);
    data_payload_bytes.addSample(inlineTxBytes, inlineTxTagSet);
  }

  // the client throughput and iops
  num_processed_chunks.addSample(totalNumChunks, requestCtx.requestTagSet);
  data_payload_bytes.addSample(totalDataLen, requestCtx.requestTagSet);

  // the throughput and iops of each user
  num_processed_chunks_per_user.addSample(totalNumChunks, requestCtx.userTagSet);
  data_payload_bytes_per_user.addSample(totalDataLen, requestCtx.userTagSet);

  // the bandwidth of each user call
  requestCtx.userCallBytes += totalDataLen;
}

/* Helper functions for building requests */

uint32_t buildFeatureFlagsFromOptions(const DebugOptions &debugOptions) {
  uint32_t featureFlags = 0;
  if (debugOptions.bypass_disk_io()) BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::BYPASS_DISKIO);
  if (debugOptions.bypass_rdma_xmit()) BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::BYPASS_RDMAXMIT);
  return featureFlags;
}

uint32_t buildFeatureFlagsFromOptions(const WriteOptions &options) {
  auto featureFlags = buildFeatureFlagsFromOptions(options.debug());
  if (options.skipDeduplication()) BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::SKIP_DEDUPLICATION);
  return featureFlags;
}

template <OpType Op, typename BatchReq, typename Options>
BatchReq buildBatchRequest(const ClientRequestContext &requestCtx,
                           const ClientId &clientId,
                           std::atomic_uint64_t &nextRequestId,
                           const StorageClient::Config &config,
                           const Options &options,
                           const flat::UserInfo &userInfo,
                           const std::vector<Op *> &ops) {
  boost::ignore_unused(clientId, nextRequestId, requestCtx, config, options, userInfo, ops);
  return BatchReq();
}

// ReadIO

static hf3fs::storage::BatchReadReq buildReadRequest(const ClientRequestContext &requestCtx,
                                                     const ClientId &clientId,
                                                     std::atomic_uint64_t &nextRequestId,
                                                     ChecksumType checksumType,
                                                     uint32_t featureFlags,
                                                     const flat::UserInfo &userInfo,
                                                     const std::vector<ReadIO *> &ops,
                                                     size_t maxInlineReadBytes) {
  std::vector<hf3fs::storage::ReadIO> payloads;
  payloads.reserve(ops.size());

  hf3fs::storage::RequestId requestId(nextRequestId.fetch_add(1));
  hf3fs::storage::MessageTag tag{clientId, requestId};

  size_t requestedBytes = 0;
  for (auto &op : ops) requestedBytes += op->length;

  size_t numInlineXmitOps = 0;
  bool inlineSmallPayload = maxInlineReadBytes > 0 && maxInlineReadBytes >= requestedBytes;

  for (auto &op : ops) {
    net::RDMARemoteBuf rdmabuf;

    op->requestId = requestId;
    op->inlineXmit = op->canInline(inlineSmallPayload);

    if (op->inlineXmit) {
      numInlineXmitOps++;
    } else {
      size_t offset = op->buffer->offsetOf(op->data);
      rdmabuf = op->buffer->toRemoteBuf(offset, op->length);
    }

    hf3fs::storage::GlobalKey key{op->routingTarget.getVersionedChainId(), op->chunkId};
    const auto readFlags = op->readFlags & ~ReadFlags::RDMAPULL;
    payloads.push_back({op->offset, op->length, std::move(key), rdmabuf, readFlags});
  }

  bytes_per_request.addSample(requestedBytes, requestCtx.requestTagSet);
  ops_per_request.addSample(ops.size(), requestCtx.requestTagSet);

  if (numInlineXmitOps == 0) {
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::RDMAXMIT_ONLY);
  } else if (numInlineXmitOps == ops.size()) {
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::INLINEXMIT_ONLY);
  }

  return hf3fs::storage::BatchReadReq{std::move(payloads),
                                      tag,
                                      requestCtx.retryCount,
                                      userInfo,
                                      featureFlags,
                                      checksumType,
                                      requestCtx.debugFlags};
}

// QueryLastChunkOp

template <>
typename hf3fs::storage::QueryLastChunkReq buildBatchRequest(const ClientRequestContext &requestCtx,
                                                             const ClientId &clientId,
                                                             std::atomic_uint64_t &nextRequestId,
                                                             const StorageClient::Config &config,
                                                             const ReadOptions &options,
                                                             const flat::UserInfo &userInfo,
                                                             const std::vector<QueryLastChunkOp *> &ops) {
  boost::ignore_unused(config);

  std::vector<hf3fs::storage::QueryLastChunkOp> payloads;
  payloads.reserve(ops.size());

  hf3fs::storage::RequestId requestId(nextRequestId.fetch_add(1));
  hf3fs::storage::MessageTag tag{clientId, requestId};

  for (auto &op : ops) {
    op->requestId = requestId;
    payloads.push_back({op->routingTarget.getVersionedChainId(), op->range});
  }

  ops_per_request.addSample(ops.size(), requestCtx.requestTagSet);

  uint32_t featureFlags = buildFeatureFlagsFromOptions(options.debug());
  return hf3fs::storage::QueryLastChunkReq{payloads,
                                           tag,
                                           requestCtx.retryCount,
                                           userInfo,
                                           featureFlags,
                                           requestCtx.debugFlags};
}

// RemoveChunksOp

template <>
typename hf3fs::storage::RemoveChunksReq buildBatchRequest(const ClientRequestContext &requestCtx,
                                                           const ClientId &clientId,
                                                           std::atomic_uint64_t &nextRequestId,
                                                           const StorageClient::Config &config,
                                                           const WriteOptions &options,
                                                           const flat::UserInfo &userInfo,
                                                           const std::vector<RemoveChunksOp *> &ops) {
  boost::ignore_unused(nextRequestId, config);

  std::vector<hf3fs::storage::RemoveChunksOp> payloads;
  payloads.reserve(ops.size());

  for (auto &op : ops) {
    hf3fs::storage::MessageTag tag{clientId, op->requestId, op->routingTarget.channel};
    payloads.push_back({.vChainId = op->routingTarget.getVersionedChainId(),
                        .chunkIdRange = op->range,
                        .tag = tag,
                        .retryCount = requestCtx.retryCount,
                        .flags = op->flags,
                        .expectedTag = op->expectedEtag,
                        .maxAccessTimestamp = op->maxAccessTimestamp});
  }

  ops_per_request.addSample(ops.size(), requestCtx.requestTagSet);

  uint32_t featureFlags = buildFeatureFlagsFromOptions(options);
  return hf3fs::storage::RemoveChunksReq{payloads, userInfo, featureFlags, requestCtx.debugFlags};
}

// TruncateChunkOp

template <>
typename hf3fs::storage::TruncateChunksReq buildBatchRequest(const ClientRequestContext &requestCtx,
                                                             const ClientId &clientId,
                                                             std::atomic_uint64_t &nextRequestId,
                                                             const StorageClient::Config &config,
                                                             const WriteOptions &options,
                                                             const flat::UserInfo &userInfo,
                                                             const std::vector<TruncateChunkOp *> &ops) {
  boost::ignore_unused(nextRequestId, config);

  std::vector<hf3fs::storage::TruncateChunkOp> payloads;
  payloads.reserve(ops.size());

  for (auto &op : ops) {
    hf3fs::storage::MessageTag tag{clientId, op->requestId, op->routingTarget.channel};
    payloads.push_back({op->routingTarget.getVersionedChainId(),
                        op->chunkId,
                        op->chunkLen,
                        op->chunkSize,
                        op->onlyExtendChunk,
                        tag,
                        requestCtx.retryCount});
  }

  ops_per_request.addSample(ops.size(), requestCtx.requestTagSet);

  uint32_t featureFlags = buildFeatureFlagsFromOptions(options);
  return hf3fs::storage::TruncateChunksReq{payloads, userInfo, featureFlags, requestCtx.debugFlags};
}

// ListChunksOp
template <>
typename hf3fs::storage::ListChunksReq buildBatchRequest(const ClientRequestContext &requestCtx,
                                                         const ClientId &clientId,
                                                         std::atomic_uint64_t &nextRequestId,
                                                         const StorageClient::Config &config,
                                                         const ReadOptions &options,
                                                         const flat::UserInfo &userInfo,
                                                         const std::vector<ListChunksOp *> &ops) {
  boost::ignore_unused(config);

  std::vector<hf3fs::storage::ListChunksOp> payloads;
  payloads.reserve(ops.size());

  hf3fs::storage::RequestId requestId(nextRequestId.fetch_add(1));
  hf3fs::storage::MessageTag tag{clientId, requestId};

  for (auto &op : ops) {
    op->requestId = requestId;
    payloads.push_back({op->routingTarget.getVersionedChainId(), op->range, op->timestampRange});
  }

  ops_per_request.addSample(ops.size(), requestCtx.requestTagSet);

  uint32_t featureFlags = buildFeatureFlagsFromOptions(options.debug());
  return hf3fs::storage::ListChunksReq{payloads,
                                       tag,
                                       requestCtx.retryCount,
                                       userInfo,
                                       featureFlags,
                                       requestCtx.debugFlags};
}

CoTryTask<void> finishBatchReadRDMAPull(std::optional<net::RDMAPullReceiver::Ticket> &ticket,
                                        BatchReadRsp &rsp,
                                        std::span<const uint32_t> pullDestinationIds,
                                        Duration reclaimTimeout) {
  if (!ticket) {
    co_return Void{};
  }
  if (UNLIKELY(!rsp.rdmaPull.valid())) {
    co_await ticket->cancelAndTakeOwned(reclaimTimeout);
    co_return makeError(StorageClientCode::kProtocolMismatch, "batchRead RDMA pull response is missing");
  }
  auto data = ticket->finish(rsp.rdmaPull);
  CO_RETURN_ON_ERROR(data);

  std::vector<net::RDMAPullDestinationSpan> expected;
  expected.reserve(pullDestinationIds.size());
  for (auto index : pullDestinationIds) {
    const auto &lengthInfo = rsp.results[index].lengthInfo;
    if (lengthInfo && *lengthInfo != 0) {
      expected.push_back({index, 0, *lengthInfo});
    }
  }
  if (UNLIKELY(data->destinations != expected)) {
    co_return makeError(StorageClientCode::kProtocolMismatch, "batchRead RDMA pull destination layout mismatch");
  }
  co_return Void{};
}

/* Helper functions for rpc communication */

template <typename Req, typename Rsp>
using MessengerMethod = CoTryTask<Rsp> (StorageMessenger::*)(const hf3fs::net::Address &,
                                                             const Req &,
                                                             const net::UserRequestOptions *,
                                                             serde::Timestamp *);

template <typename Req, typename Rsp, auto Method>
CoTryTask<Rsp> StorageClientImpl::callMessengerMethod(StorageMessenger &messenger,
                                                      ClientRequestContext &requestCtx,
                                                      const hf3fs::flat::NodeInfo &nodeInfo,
                                                      const Req &request,
                                                      net::RDMAAffinity affinity) {
  auto [xmitTypeTagSet, xmitType] = [&]() -> std::pair<const monitor::TagSet &, XmitType> {
    if constexpr (requires { request.featureFlags; }) {
      if (BITFLAGS_CONTAIN(request.featureFlags, hf3fs::storage::FeatureFlags::RDMAXMIT_ONLY))
        return {requestCtx.rdmaTxTagSet, XmitType::RDMA};
      if (BITFLAGS_CONTAIN(request.featureFlags, hf3fs::storage::FeatureFlags::INLINEXMIT_ONLY))
        return {requestCtx.inlineTxTagSet, XmitType::Inline};
      return {requestCtx.mixedTxTagSet, XmitType::Mixed};
    }
    return {requestCtx.inlineTxTagSet, XmitType::Inline};
  }();

  // log the waiting time before communication starts
  requestCtx.logWaitingTime(xmitTypeTagSet);

  monitor::ScopedLatencyWriter latencyWriter(request_latency, xmitTypeTagSet);
  monitor::ScopedCounterWriter inflightRequests(
      inflight_requests,
      atomic_inflight_requests[static_cast<size_t>(requestCtx.methodType)][static_cast<size_t>(xmitType)].value,
      1 /*value*/,
      xmitTypeTagSet);

  net::UserRequestOptions options;
  options.timeout = requestCtx.requestTimeout;
  options.sendRetryTimes = 1;
  // Messenger owns timeout fencing, including the protected RDMA pull protocol.

  if (auto reqInfo = RequestInfo::get(); reqInfo && reqInfo->canceled()) {
    XLOGF(WARN, "Request {} {} canceled", reqInfo->describe(), fmt::ptr(&request));
    co_return makeError(StorageClientCode::kRequestCanceled);
  }

  // All addresses of this node: the net layer picks a healthy one and fails over.
  auto address = messenger.selectAddresses(nodeInfo);
  if (UNLIKELY(affinity.required)) {
    if (!affinity.allowed) co_return makeError(StorageClientCode::kInvalidArg, "no common HCA for atomic operation");
    if constexpr (requires { request.featureFlags; }) {
      if (BITFLAGS_CONTAIN(request.featureFlags, FeatureFlags::BYPASS_RDMAXMIT) ||
          BITFLAGS_CONTAIN(request.featureFlags, FeatureFlags::BYPASS_DISKIO)) {
        co_return makeError(StorageClientCode::kInvalidArg, "GDR does not support bypassing IO");
      }
    }
    address.affinity = affinity;
  }
  if (UNLIKELY(address.empty())) {
    XLOGF(DBG1, "No RDMA interface found on node: {:?}", nodeInfo);
    co_return makeError(StorageClientCode::kNoRDMAInterface);
  }

  serde::Timestamp timestamp;
  auto response =
      FAULT_INJECTION_POINT(requestCtx.debugFlags.injectClientError(),
                            makeError(StorageClientCode::kCommError),
                            (co_await std::invoke(Method, messenger, address, request, &options, &timestamp)));

  XLOGF_IF(WARN,
           latencyWriter.getElapsedTime() > requestCtx.requestTimeout * 2,
           "Latency higher than expected, request: {}, timeout: {}, latency: {}, host: {}, address: {}",
           fmt::ptr(&request),
           requestCtx.requestTimeout,
           Duration(latencyWriter.getElapsedTime()).asMs(),
           nodeInfo.app.hostname,
           address);

  if (response) {
    inflight_time.addSample(timestamp.inflightLatency(), xmitTypeTagSet);
    server_latency.addSample(timestamp.serverLatency(), xmitTypeTagSet);
    network_latency.addSample(timestamp.networkLatency(), xmitTypeTagSet);
  } else {
    auto code = response.error().code();
    if (code == RPCCode::kConnectTimeout || code == RPCCode::kTimeout || code == RPCCode::kSendFailed) {
      // Endpoint failover is handled inside the net layer (per-address health).
      XLOGF(WARN, "Endpoint failure for NodeId({}) at address {}", nodeInfo.app.nodeId, address);
    }
    XLOGF(ERR,
          "Call messenger error: {}, {} request: {}, usercall: #{}, timeout: {}, latency: {}, host: {}, address: {}",
          response.error(),
          nameof::nameof_short_type<Req>(),
          fmt::ptr(&request),
          requestCtx.userCallId,
          requestCtx.requestTimeout,
          Duration(latencyWriter.getElapsedTime()).asMs(),
          nodeInfo.app.hostname,
          address);
  }

  co_return response;
}

template <IOType IO>
bool validateDataRange(const std::vector<IO *> &ios, size_t maxDataLen, bool checkOverlappingBuffers) {
  std::vector<IO *> sortedIOs(begin(ios), end(ios));

  if (checkOverlappingBuffers) {
    std::sort(begin(sortedIOs), end(sortedIOs), [](const IO *a, const IO *b) { return a->data < b->data; });
  }

  IO *lastIO = nullptr;

  for (size_t ioIndex = 0; ioIndex < sortedIOs.size(); ioIndex++) {
    auto io = sortedIOs[ioIndex];
    auto dataLen = io->dataLen();

    if (!io->validateDataRange()) {
      setErrorCodeOfOps(sortedIOs, Status(StorageClientCode::kInvalidArg));
      return false;
    }

    if (dataLen > maxDataLen) {
      XLOGF(ERR,
            "#{}/{} Data length of {} operation {} is greater than max value {}",
            ioIndex + 1,
            ios.size(),
            nameof::nameof_short_type<IO>(),
            dataLen,
            maxDataLen);
      setErrorCodeOfOps(sortedIOs, Status(StorageClientCode::kInvalidArg));
      return false;
    }

    if (checkOverlappingBuffers && lastIO != nullptr && io->data != nullptr && io->data < lastIO->dataEnd()) {
      XLOGF(ERR,
            "#{}/{} User data overlaps: current data starts at {}, ends at {}, length {}; "
            "last data starts at {}, ends at {}, length {}",
            ioIndex + 1,
            ios.size(),
            fmt::ptr(io->data),
            fmt::ptr(io->dataEnd()),
            io->length,
            fmt::ptr(lastIO->data),
            fmt::ptr(lastIO->dataEnd()),
            lastIO->length);
      setErrorCodeOfOps(sortedIOs, Status(StorageClientCode::kInvalidArg));
      return false;
    }

    lastIO = io;
  }

  return true;
}

template <OpType Op>
std::vector<std::vector<Op *>> buildBatchesFromOps(ClientRequestContext &requestCtx,
                                                   const std::vector<Op *> &ops,
                                                   const size_t maxBatchSize,
                                                   const size_t maxBatchBytes,
                                                   const bool randomShuffle,
                                                   StorageClient::BatchPackingMode packingMode,
                                                   const bool groupByChain = false,
                                                   const bool uniqueChunkIdsPerBatch = false) {
  struct GroupKey {
    NodeId node;
    ChainId chain;
    net::RDMAAffinity affinity;
    bool operator==(const GroupKey &) const = default;
  };
  struct GroupKeyHash {
    size_t operator()(const GroupKey &key) const {
      return folly::hash::hash_combine(key.node, key.chain, key.affinity.key());
    }
  };

  std::unordered_map<GroupKey, std::vector<Op *>, GroupKeyHash> groupedOps;

  for (auto op : ops) {
    auto nodeId = op->routingTarget.targetInfo.nodeId;
    auto chainId = groupByChain ? ChainId(op->routingTarget.chainId) : ChainId(0);
    net::RDMAAffinity affinity;
    if constexpr (requires { op->affinity(); }) affinity = op->affinity();
    groupedOps[{nodeId, chainId, affinity}].push_back(op);
  }

  static auto calcAvgSize = [](size_t total, size_t max) {
    XLOGF_IF(FATAL, max == 0, "Invalid argument: total {} max {}", total, max);
    if (total == 0) return max;
    size_t n = 1 + (total - 1) / max;
    size_t avg = 1 + (total - 1) / n;
    return std::min(avg, max);
  };

  // Track the number of batches per node for metrics
  std::unordered_map<NodeId, size_t> numBatchesPerNode;
  std::vector<std::vector<Op *>> batches;

  for (const auto &[groupKey, groupOps] : groupedOps) {
    // Partition into inline and non-inline sub-groups to ensure homogeneous batches.
    // This allows inline-only batches to skip concurrency semaphores.
    std::array<std::vector<Op *>, 2> xmitGroups;
    if constexpr (requires(Op op) { op.inlineOnly(); }) {
      for (auto op : groupOps) {
        xmitGroups[op->inlineOnly() ? 0 : 1].push_back(op);
      }
    } else {
      xmitGroups[0] = groupOps;
    }

    for (const auto &xmitOps : xmitGroups) {
      if (xmitOps.empty()) continue;

      size_t batchChunks = 0;
      size_t batchBytes = 0;
      size_t numBatches = 0;
      std::vector<Op *> batchOps;
      std::unordered_set<ChunkId> batchChunkIds;

      size_t remainingChunks = std::accumulate(xmitOps.begin(), xmitOps.end(), 0ULL, [](size_t s, auto op) {
        return s + op->numChunkIds();
      });
      size_t remainingBytes =
          std::accumulate(xmitOps.begin(), xmitOps.end(), 0ULL, [](size_t s, auto op) { return s + op->dataLen(); });
      size_t avgBatchSize = calcAvgSize(remainingChunks, maxBatchSize);
      size_t avgBatchBytes = calcAvgSize(remainingBytes, maxBatchBytes);

      for (size_t opIndex = 0; opIndex < xmitOps.size(); opIndex++) {
        auto op = xmitOps[opIndex];
        auto numChunks = op->numChunkIds();
        auto dataLen = op->dataLen();

        // Only materialize the full chunkIds vector when uniqueChunkIdsPerBatch is enabled.
        std::vector<ChunkId> opChunkIds;
        bool chunkIdConflict = false;
        if (uniqueChunkIdsPerBatch) {
          opChunkIds = op->chunkIds();
          chunkIdConflict = std::any_of(opChunkIds.begin(), opChunkIds.end(), [&](const auto &chunkId) {
            return batchChunkIds.contains(chunkId);
          });
        }

        bool split = false;
        // An oversized atomic operation can occupy an otherwise empty batch.
        if (!batchOps.empty()) {
          const bool exceedsChunkLimit = batchChunks > maxBatchSize || numChunks > maxBatchSize - batchChunks;
          const bool exceedsByteLimit = batchBytes > maxBatchBytes || dataLen > maxBatchBytes - batchBytes;
          split = exceedsChunkLimit || exceedsByteLimit;

          // Check balancing only when the next operation fits both hard limits.
          if (!split && packingMode == StorageClient::BatchPackingMode::Balanced) {
            const bool splitToBalanceChunks =
                batchChunks + numChunks >= avgBatchSize && remainingChunks > maxBatchSize - batchChunks;
            const bool splitToBalanceBytes =
                batchBytes + dataLen >= avgBatchBytes && remainingBytes > maxBatchBytes - batchBytes;
            split = splitToBalanceChunks || splitToBalanceBytes;
          }
        }
        if (chunkIdConflict || split) {
          // add a batch of ops
          batches.emplace_back(std::move(batchOps));
          batchOps.clear();
          batchChunkIds.clear();
          batchChunks = 0;
          batchBytes = 0;
          numBatches++;
        }

        if (uniqueChunkIdsPerBatch) {
          batchChunkIds.insert(opChunkIds.begin(), opChunkIds.end());
        }

        batchOps.push_back(op);
        batchChunks += numChunks;
        batchBytes += dataLen;
        remainingChunks -= numChunks;
        remainingBytes -= dataLen;
      }

      if (!batchOps.empty()) {
        // add the last batch of ops
        batches.emplace_back(std::move(batchOps));
        numBatches++;
      }

      const auto &nodeId = groupKey.node;
      numBatchesPerNode[nodeId] += numBatches;
    }
  }

  for (const auto &[nodeId, numBatches] : numBatchesPerNode) {
    requests_per_server.addSample(numBatches, requestCtx.requestTagSet);
  }

  accessed_servers_per_user_call.addSample(numBatchesPerNode.size(), requestCtx.requestTagSet);
  requests_per_user_call.addSample(batches.size(), requestCtx.requestTagSet);
  ops_per_user_call.addSample(ops.size(), requestCtx.requestTagSet);

  if (randomShuffle) {
    static thread_local std::mt19937 generator;
    std::shuffle(batches.begin(), batches.end(), generator);
  }

  return batches;
}

// Queues every slice after the first on the executor, then starts the first slice on the caller.
// Batches within a slice still start inline, so each extra slice costs two executor handoffs:
// one to start it and one to rejoin the caller's executor when it completes.
static CoTask<void> dispatchBatchSlices(std::vector<CoTask<bool>> tasks, size_t sliceSize) {
  const folly::Executor::KeepAlive<> executor = co_await folly::coro::co_current_executor;
  std::vector<folly::coro::TaskWithExecutor<std::vector<bool>>> otherSlices;
  otherSlices.reserve((tasks.size() - 1) / sliceSize);
  for (size_t begin = sliceSize; begin < tasks.size(); begin += sliceSize) {
    const auto first = tasks.begin() + begin;
    const auto last = tasks.begin() + std::min(begin + sliceSize, tasks.size());
    std::vector<CoTask<bool>> slice(std::make_move_iterator(first), std::make_move_iterator(last));
    otherSlices.push_back(folly::coro::collectAllRange(std::move(slice)).scheduleOn(executor));
  }
  tasks.erase(tasks.begin() + sliceSize, tasks.end());
  // collectAll starts its arguments in order, so the other slices are queued before the caller
  // spends time starting its own slice.
  co_await folly::coro::collectAll(folly::coro::collectAllRange(std::move(otherSlices)),
                                   folly::coro::collectAllRange(std::move(tasks)));
}

template <OpType Op>
CoTask<void> StorageClientImpl::processBatches(ClientRequestContext &requestCtx,
                                               const std::vector<std::vector<Op *>> &batches,
                                               BatchProcessFunc<Op> processFunc,
                                               const HotLoadOperationConcurrency &config) {
  // Plain tasks start inline: each batch runs until its RPC is in flight before the next batch
  // starts. max_dispatch_slice_size spreads that work.
  std::vector<CoTask<bool>> tasks;
  tasks.reserve(batches.size());

  for (size_t index = 0; index < batches.size(); index++) {
    const auto &ops = batches[index];
    if (!ops.empty()) {
      const NodeId &nodeId = ops.front()->routingTarget.targetInfo.nodeId;
      tasks.push_back(processFunc(index, nodeId, ops));
    }
  }

  XLOGF_IF(DFATAL, tasks.empty() && !batches.empty(), "processBatches: all {} batches are empty", batches.size());

  if (tasks.size() == 1) {
    // No sibling tasks to cancel or coordinate: retain the caller's executor
    // and cancellation token without allocating a merged cancellation state.
    co_await std::move(tasks.front());
  } else if (!tasks.empty()) {
    // max_concurrent_batches_per_call: 0 = unlimited, 1 = sequential, N = at most N concurrent.
    const size_t maxConcurrency = config.effectiveBatchConcurrency();
    const size_t windowSize = maxConcurrency == 0 ? tasks.size() : maxConcurrency;
    const size_t sliceSize = config.max_dispatch_slice_size();
    if (sliceSize == 0 || windowSize < tasks.size()) {
      // A worker whose batch completes while the caller is still starting batches starts the
      // next one on its own thread, so long calls get some parallel dispatch here too.
      co_await folly::coro::collectAllWindowed(std::move(tasks), windowSize);
    } else if (tasks.size() > sliceSize) {
      co_await dispatchBatchSlices(std::move(tasks), sliceSize);
    } else {
      // The call fits in one slice: collectAllRange avoids collectAllWindowed's mutex, whose
      // contended acquisitions when batches complete each cost an extra executor handoff.
      co_await folly::coro::collectAllRange(std::move(tasks));
    }
  }
}

// Share result-level fault injection and success accounting with merged queries.
// Query operations retain their existing resultLen() byte-accounting convention.
template <OpType Op, typename Results>
static void completeBatchRequest(ClientRequestContext &requestCtx,
                                 const std::vector<Op *> &ops,
                                 Results &results,
                                 UpdateChannelAllocator &chanAllocator,
                                 SteadyClock::time_point startTime) {
  size_t rdmaTxBytes = 0;
  size_t inlineTxBytes = 0;
  size_t rdmaTxOps = 0;
  size_t inlineTxOps = 0;
  size_t totalDataLen = 0;
  size_t totalNumChunks = 0;

  const auto &rdmaTxTagSet = requestCtx.rdmaTxTagSet;
  const auto &inlineTxTagSet = requestCtx.inlineTxTagSet;
  auto rdmabuf_bytes_per_operation = bytes_per_operation.getRecoderWithTag(rdmaTxTagSet);
  auto inline_bytes_per_operation = bytes_per_operation.getRecoderWithTag(inlineTxTagSet);

  auto chanBatch = chanAllocator.batch();

  for (uint32_t opIdx = 0; opIdx < results.size(); opIdx++) {
    auto &op = ops[opIdx];
    auto &result = results[opIdx];

    if constexpr (requires { result.statusCode; }) {
      result.statusCode = FAULT_INJECTION_POINT(requestCtx.debugFlags.injectClientError(),
                                                makeError(StorageClientCode::kRemoteIOError),
                                                result.statusCode);
    } else {
      result.lengthInfo = FAULT_INJECTION_POINT(requestCtx.debugFlags.injectClientError(),
                                                makeError(StorageClientCode::kRemoteIOError),
                                                result.lengthInfo);
    }

    op->setResult(std::move(result));

    XLOGF_IF(DFATAL,
             op->statusCode() == StorageClientCode::kDuplicateUpdate,
             "[BUG] Operation {} {} has an unexpected status code: {}, routing target: {}",
             fmt::ptr(op),
             op->requestId,
             op->statusCode(),
             op->routingTarget);

    if (op->statusCode() == StatusCode::kOK) {
      XLOGF_IF(DBG3,
               requestCtx.retryCount > 0,
               "Operation {} {} with id {} done, #{} retry, routing target: {}, chunk range: {}",
               nameof::nameof_short_type<Op>(),
               fmt::ptr(op),
               op->requestId,
               requestCtx.retryCount,
               op->routingTarget,
               op->chunkRange());

      auto opResultLen = op->resultLen();
      auto opNumChunks = op->numProcessedChunks();
      totalDataLen += opResultLen;
      totalNumChunks += opNumChunks;
      op->releaseChannel(chanBatch);

      bool isInline = false;
      constexpr bool ioBaseType = std::is_base_of_v<IOBase, Op>;
      if constexpr (ioBaseType) isInline = op->inlineXmit;

      if (isInline) {
        inlineTxOps++;
        inlineTxBytes += opResultLen;
        inline_bytes_per_operation->addSample(opResultLen);
      } else {
        rdmaTxOps++;
        rdmaTxBytes += opResultLen;
        rdmabuf_bytes_per_operation->addSample(opResultLen);
      }
    }
  }

  Duration elapsedTime(hf3fs::SteadyClock::now() - startTime);
  double bytesPerSec = requestCtx.computeBandwidth(totalDataLen, elapsedTime);
  if (bytesPerSec > 0.0) request_bw.addSample(bytesPerSec, requestCtx.requestTagSet);

  reportTxMetrics(requestCtx,
                  totalNumChunks,
                  totalDataLen,
                  rdmaTxTagSet,
                  rdmaTxOps,
                  rdmaTxBytes,
                  inlineTxTagSet,
                  inlineTxOps,
                  inlineTxBytes);
}

template <typename Op>
static net::RDMAAffinity batchAffinity(const std::vector<Op *> &ops) {
  net::RDMAAffinity affinity;
  if constexpr (requires(Op &op) { op.affinity(); }) {
    for (auto op : ops) affinity = affinity & op->affinity();
  }
  return affinity;
}

template <OpType Op, typename BatchReq, typename BatchRsp, auto Method>
CoTryTask<BatchRsp> StorageClientImpl::sendBatchRequest(StorageMessenger &messenger,
                                                        ClientRequestContext &requestCtx,
                                                        std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo,
                                                        const NodeId &nodeId,
                                                        const BatchReq &batchReq,
                                                        const std::vector<Op *> &ops,
                                                        std::function<CoTryTask<void>(BatchRsp &)> beforeCommit) {
  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    setErrorCodeOfOps(ops, nodeInfo.error());
    co_return makeError(nodeInfo.error());
  }

  auto startTime = hf3fs::SteadyClock::now();
  auto response = co_await callMessengerMethod<BatchReq, BatchRsp, Method>(messenger,
                                                                           requestCtx,
                                                                           *nodeInfo,
                                                                           batchReq,
                                                                           batchAffinity(ops));

  if (!response) {
    XLOGF(ERR,
          "Cannot communicate with node {}, error: {}, request: {} {} ops, usercall: #{}",
          nodeInfo->app.nodeId,
          response.error(),
          ops.size(),
          nameof::nameof_short_type<Op>(),
          requestCtx.userCallId);
    setErrorCodeOfOps(ops, response.error());
    co_return response;
  }

  auto &results = (*response).results;

  if (results.size() != ops.size()) {
    XLOGF(DFATAL, "[BUG] Unexpected length of results: {}, expected value: {}", results.size(), ops.size());
    setErrorCodeOfOps(ops, Status(StorageClientCode::kFoundBug));
    co_return makeError(StorageClientCode::kFoundBug);
  }

  if (beforeCommit) {
    auto commitResult = co_await beforeCommit(*response);
    if (UNLIKELY(!commitResult)) {
      setErrorCodeOfOps(ops, commitResult.error());
      co_return makeError(std::move(commitResult.error()));
    }
  }

  completeBatchRequest(requestCtx, ops, results, chanAllocator_, startTime);

  co_return response;
}

/* StorageClientImpl */

StorageClientImpl::StorageClientImpl(const ClientId &clientId,
                                     const Config &config,
                                     hf3fs::client::ICommonMgmtdClient &mgmtdClient)
    : StorageClient(clientId, config),
      clientStarted_(false),
      mgmtdClient_(mgmtdClient),
      messenger_(config_.net_client(), [&config] { return config.keep_transport_on_non_rdma_timeout(); }),
      messengerForUpdates_(config_.net_client_for_updates(),
                           [&config] { return config.keep_transport_on_non_rdma_timeout(); }),
      chanAllocator_(UpdateChannelAllocator::kMaxNumChannels),
      readConcurrencyLimit_(config_.traffic_control().read()),
      writeConcurrencyLimit_(config_.traffic_control().write()),
      queryConcurrencyLimit_(config_.traffic_control().query()),
      removeConcurrencyLimit_(config_.traffic_control().remove()),
      truncateConcurrencyLimit_(config_.traffic_control().truncate()) {}

StorageClientImpl::~StorageClientImpl() { stop(); }

Result<Void> StorageClientImpl::start(folly::Executor::KeepAlive<>) {
  XLOGF(INFO, "Starting storage client {}", clientId_);

  if (clientStarted_) {
    XLOGF(INFO, "Storage client {} already started", clientId_);
    return Void{};
  }

  // atomic counter arrays are statically zero-initialized; no per-method init needed.

  userInfo_ = flat::UserInfo(flat::Uid(::getuid()), flat::Gid(::getgid()));
  XLOGF(INFO, "Storage client {} default user info: {}/{}", clientId_, userInfo_.uid, userInfo_.gid);

  auto msgrInit = messenger_.start("StorageMsgr");

  if (!msgrInit) {
    XLOGF(CRITICAL, "Failed to start storage messenger of {}", clientId_);
    return msgrInit;
  }

  if (config_.create_net_client_for_updates()) {
    auto msgrInit = messengerForUpdates_.start("StorageMsgrUpdates");

    if (!msgrInit) {
      XLOGF(CRITICAL, "Failed to start storage messenger (for updates) of {}", clientId_);
      return msgrInit;
    }
  }

  XLOGF(INFO, "Storage client {} is getting the first routing info", clientId_);
  auto routingInfo = mgmtdClient_.getRoutingInfo();

  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    XLOGF(CRITICAL, "Failed to get the first routing info");
    return makeError(StorageClientCode::kRoutingError);
  }

  setCurrentRoutingInfo(routingInfo);

  bool addListenerOK = mgmtdClient_.addRoutingInfoListener(fmt::to_string(clientId_), [this](auto &&routingInfo) {
    setCurrentRoutingInfo(std::forward<decltype(routingInfo)>(routingInfo));
  });

  if (!addListenerOK) {
    XLOGF(CRITICAL, "Failed to add routing info listener with name {}", fmt::to_string(clientId_));
    return makeError(StorageClientCode::kRoutingError);
  }

  if (config_.warmup_connections_on_startup()) {
    warmupConnections(routingInfo);
  }

  XLOGF(INFO, "Storage client {} started", clientId_);
  clientStarted_ = true;

  return Void{};
}

void StorageClientImpl::stop() {
  XLOGF(INFO, "Stopping storage client {}", clientId_);

  if (!clientStarted_) {
    XLOGF(INFO, "Storage client {} already stopped or not started", clientId_);
    return;
  }

  bool removeListenerOK = mgmtdClient_.removeRoutingInfoListener(fmt::to_string(clientId_));

  if (!removeListenerOK) {
    XLOGF(DFATAL, "Failed to remove routing info listener with name {}", fmt::to_string(clientId_));
  }

  XLOGF(INFO, "Stopping storage messenger of {}", clientId_);
  messenger_.stopAndJoin();

  if (config_.create_net_client_for_updates()) {
    XLOGF(INFO, "Stopping storage messenger (for updates) of {}", clientId_);
    messengerForUpdates_.stopAndJoin();
  }

  clientStarted_ = false;

  XLOGF(INFO, "Storage client {} stopped", clientId_);
}

void StorageClientImpl::warmupConnections(const std::shared_ptr<hf3fs::client::RoutingInfo const> &routingInfo) {
  std::vector<NodeId> storageNodeIds;
  for (const auto &[nodeId, nodeInfo] : routingInfo->raw()->nodes) {
    if (nodeInfo.type == flat::NodeType::STORAGE && flat::selectActiveNode()(nodeInfo)) {
      storageNodeIds.push_back(nodeId);
    }
  }

  if (storageNodeIds.empty()) return;

  XLOGF(INFO, "Storage client {} warming up connections to {} storage nodes", clientId_, storageNodeIds.size());

#ifndef NDEBUG
  const static int kWarmupRounds = 1;
#else
  const static int kWarmupRounds = 2;
#endif

  for (int round = 0; round < kWarmupRounds; round++) {
    folly::coro::blockingWait([&]() -> folly::coro::Task<void> {
      std::vector<folly::coro::TaskWithExecutor<void>> tasks;
      tasks.reserve(storageNodeIds.size());
      for (auto nodeId : storageNodeIds) {
        tasks.push_back([](StorageClientImpl *self, NodeId nid, int r) -> folly::coro::Task<void> {
          auto result = co_await self->querySpaceInfo(nid);
          if (result.hasError()) {
            XLOGF(WARN, "Warmup round #{} querySpaceInfo to {} failed: {}", r, nid, result.error());
          }
        }(this, nodeId, round)
                                                                              .scheduleOn(getBgExecutor()));
      }
      co_await folly::coro::collectAllRange(std::move(tasks));
    }());
  }

  XLOGF(INFO, "Storage client {} warmup complete", clientId_);
}

void StorageClientImpl::updateCurrentRoutingInfo(std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo) {
  auto r = routingInfo->raw();
  SlimRoutingInfo slimRoutingInfo;

  for (auto &[chainId, chainInfo] : r->chains) {
    SlimChainInfo slimChain{};
    slimChain.chainId = chainId;
    slimChain.version = chainInfo.chainVersion;
    slimChain.routingInfoVer = r->routingInfoVersion;
    slimChain.totalNumTargets = chainInfo.targets.size();

    if (chainInfo.chainId != chainId) {
      XLOGF(ERR,
            "Unexpected chain id {}, expected value {}, routing version {}",
            chainInfo.chainId,
            chainId,
            routingInfo->raw()->routingInfoVersion);
      continue;
    }

    std::vector<SlimTargetInfo> servingTargets;
    servingTargets.reserve(chainInfo.targets.size());
    bool hasError = false;
    for (const auto &target : chainInfo.targets) {
      XLOGF(DBG7,
            "Storage target {} on {}@{}, state: {}, routing version {}",
            target.targetId,
            chainInfo.chainId,
            chainInfo.chainVersion,
            toStringView(target.publicState),
            routingInfo->raw()->routingInfoVersion);

      if (target.publicState != hf3fs::flat::PublicTargetState::SERVING) {
        XLOGF(DBG5,
              "Found the first non-serving target {} on {}@{}, routing version {}: {}",
              target.targetId,
              chainInfo.chainId,
              chainInfo.chainVersion,
              routingInfo->raw()->routingInfoVersion,
              chainInfo);
        break;
      }

      auto targetInfo = getTargetInfo(routingInfo, target.targetId);
      if (!targetInfo) {
        hasError = true;
        break;
      }

      servingTargets.push_back({TargetId(targetInfo->targetId), NodeId(*targetInfo->nodeId)});
    }
    if (hasError) {
      continue;
    }

    XLOGF_IF(DBG3,
             servingTargets.size() < chainInfo.targets.size(),
             "Number of reachable targets {} is less than {} targets on {}@{}, routing version {}: {}",
             servingTargets.size(),
             chainInfo.targets.size(),
             chainInfo.chainId,
             chainInfo.chainVersion,
             routingInfo->raw()->routingInfoVersion,
             chainInfo);

    slimChain.servingTargets = std::move(servingTargets);
    slimRoutingInfo.chains[chainId] = std::move(slimChain);
  }

  CompleteRoutingInfo completeRoutingInfo{.routingInfo = *routingInfo, .slimRoutingInfo = std::move(slimRoutingInfo)};
  auto newRoutingInfo = std::make_shared<CompleteRoutingInfo>(std::move(completeRoutingInfo));
  currentRoutingInfo_.store(newRoutingInfo, std::memory_order_release);
  TargetSelectionStrategy::resetGlobalState();

  // Only clear failure/cooldown state of updated chains: an entry is keyed by
  // (targetId, chainId, chainVer) and becomes stale once its chain disappears from the
  // routing info or advances to a new chain version. State of unchanged chains is kept.
  {
    const auto &chains = newRoutingInfo->slimRoutingInfo.chains;
    std::vector<TargetOnChain> staleEntries;
    for (const auto &[target, state] : targetFailureState_) {
      const auto &[targetId, chainId, chainVer] = target;
      auto it = chains.find(chainId);
      if (it == chains.end() || it->second.version != chainVer) staleEntries.push_back(target);
    }
    for (const auto &target : staleEntries) targetFailureState_.erase(target);
  }
}

void StorageClientImpl::setCurrentRoutingInfo(std::shared_ptr<hf3fs::client::RoutingInfo const> latestRoutingInfo) {
  if (latestRoutingInfo == nullptr || latestRoutingInfo->raw() == nullptr) {
    XLOGF(DFATAL, "Latest (raw) routing info is null");
    return;
  }

  auto currentRoutingInfo = getCurrentRoutingInfo();

  if (currentRoutingInfo == nullptr) {
    XLOGF(INFO, "First routing info obtained: {}", latestRoutingInfo->raw()->routingInfoVersion);
    return updateCurrentRoutingInfo(std::move(latestRoutingInfo));
  }

  if (currentRoutingInfo->raw()->routingInfoVersion == latestRoutingInfo->raw()->routingInfoVersion) {
    XLOGF(DBG3, "Routing info version not updated: {}", latestRoutingInfo->raw()->routingInfoVersion);
    return;
  } else {
    XLOGF(INFO,
          "Routing info version updated: {} ==> {}",
          currentRoutingInfo->raw()->routingInfoVersion,
          latestRoutingInfo->raw()->routingInfoVersion);
  }

  for (const auto &[chainId, oldChainInfo] : currentRoutingInfo->raw()->chains) {
    if (oldChainInfo.targets.size() <= 1) continue;  // skip single replica chain

    auto newChainInfo = getChainInfo(latestRoutingInfo, chainId);

    if (!newChainInfo) {
      XLOGF(ERR, "Cannot find {} in latest routing info {}", chainId, latestRoutingInfo->raw()->routingInfoVersion);
      continue;
    }

    if (oldChainInfo.chainVersion != newChainInfo->chainVersion) {
      XLOGF(INFO,
            "Replication chain updated {}@{} ==> {}@{}: {}",
            oldChainInfo.chainId,
            oldChainInfo.chainVersion,
            newChainInfo->chainId,
            newChainInfo->chainVersion,
            *newChainInfo);
    }

    if (newChainInfo->targets.empty()) {
      XLOGF(DFATAL,
            "Target list of {}@{} is empty: {}",
            newChainInfo->chainId,
            newChainInfo->chainVersion,
            *newChainInfo);
    }

    for (size_t targetIndex = 0; targetIndex < newChainInfo->targets.size(); targetIndex++) {
      const auto &targetInfo = newChainInfo->targets[targetIndex];
      XLOGF_IF(DBG3,
               targetInfo.publicState != flat::PublicTargetState::SERVING,
               "#{} storage target {} on chain {}@{} not serving: {}",
               targetIndex,
               targetInfo.targetId,
               newChainInfo->chainId,
               newChainInfo->chainVersion,
               magic_enum::enum_name(targetInfo.publicState));
    }
  }

  return updateCurrentRoutingInfo(std::move(latestRoutingInfo));
};

WriteIO StorageClientImpl::createWriteIO(ChainId chainId,
                                         const ChunkId &chunkId,
                                         uint32_t offset,
                                         uint32_t length,
                                         uint32_t chunkSize,
                                         uint8_t *data,
                                         IOBuffer *buffer,
                                         void *userCtx) {
  return StorageClient::createWriteIO(chainId, chunkId, offset, length, chunkSize, data, buffer, userCtx);
}

UpdateOp StorageClientImpl::createWriteUpdate(ChainId chainId,
                                              const ChunkId &chunkId,
                                              uint32_t offset,
                                              uint32_t length,
                                              uint32_t chunkSize,
                                              uint8_t *data,
                                              IOBuffer *buffer,
                                              UpdateFlags flags,
                                              const ETag &expectedTag,
                                              const ETag &desiredTag,
                                              std::optional<ChecksumInfo> checksum,
                                              uint64_t maxAccessTimestamp,
                                              const AccessTimestamp &accessTimestamp,
                                              void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return WriteUpdate{requestId,
                     chainId,
                     chunkId,
                     offset,
                     length,
                     chunkSize,
                     data,
                     buffer,
                     flags,
                     expectedTag,
                     desiredTag,
                     checksum,
                     maxAccessTimestamp,
                     accessTimestamp,
                     userCtx};
}

UpdateOp StorageClientImpl::createTruncateUpdate(ChainId chainId,
                                                 const ChunkId &chunkId,
                                                 uint32_t chunkLen,
                                                 uint32_t chunkSize,
                                                 bool onlyExtendChunk,
                                                 UpdateFlags flags,
                                                 const ETag &expectedTag,
                                                 const ETag &desiredTag,
                                                 uint64_t maxAccessTimestamp,
                                                 const AccessTimestamp &accessTimestamp,
                                                 void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return TruncateUpdate{requestId,
                        chainId,
                        chunkId,
                        chunkLen,
                        chunkSize,
                        onlyExtendChunk,
                        flags,
                        expectedTag,
                        desiredTag,
                        maxAccessTimestamp,
                        accessTimestamp,
                        userCtx};
}

UpdateOp StorageClientImpl::createRemoveUpdate(ChainId chainId,
                                               const ChunkId &chunkId,
                                               UpdateFlags flags,
                                               const ETag &expectedTag,
                                               uint64_t maxAccessTimestamp,
                                               void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return RemoveUpdate{requestId, chainId, chunkId, flags, expectedTag, maxAccessTimestamp, userCtx};
}

UpdateOp StorageClientImpl::createReadLockUpdate(ChainId chainId,
                                                 const ChunkId &chunkId,
                                                 const ETag &expectedTag,
                                                 std::span<const uint8_t> expectedInlineData,
                                                 UpdateFlags flags,
                                                 void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  UpdateOp op{requestId,
              chainId,
              chunkId,
              0 /*offset*/,
              0 /*length*/,
              0 /*chunkSize*/,
              nullptr /*data*/,
              nullptr /*buffer*/,
              UpdateType::READ_LOCK,
              flags,
              expectedTag,
              "" /*desiredTag*/,
              std::nullopt /*checksum*/,
              0 /*maxAccessTimestamp*/,
              AccessTimestamp{},
              userCtx};
  if (!expectedInlineData.empty()) {
    op.expectedInlineData_.assign(expectedInlineData.begin(), expectedInlineData.end());
  }
  return op;
}

template <OpType Op>
CoTask<void> StorageClientImpl::processReadBatches(ClientRequestContext &requestCtx,
                                                   std::shared_ptr<const hf3fs::client::RoutingInfo> routingInfo,
                                                   const std::vector<Op *> &ops,
                                                   const flat::UserInfo &userInfo,
                                                   const ReadOptions &options) {
  const auto &config = config_.traffic_control().read();
  const size_t maxOps = config.max_batch_size();
  const size_t maxBytes = config.max_batch_bytes();
  const auto batchingStart = SteadyClock::now();
  auto batches = buildBatchesFromOps(requestCtx,
                                     ops,
                                     maxOps,
                                     maxBytes,
                                     config.random_shuffle_requests(),
                                     config.batch_packing_mode());
  const auto batchesReady = SteadyClock::now();
  batching_latency.addSample(batchesReady - batchingStart, requestCtx.requestTagSet);
  auto send = [&](size_t, const NodeId &node, const std::vector<Op *> &batch) -> CoTask<bool> {
    batch_queue_latency.addSample(SteadyClock::now() - batchesReady, requestCtx.requestTagSet);
    co_return co_await submitReadBatch(requestCtx, routingInfo, node, batch, userInfo, options, maxOps, maxBytes);
  };
  // Every original batch occupies one slot, including batches sent by another caller.
  co_await processBatches<Op>(requestCtx, batches, send, config);
}

template CoTask<void> StorageClientImpl::processReadBatches<ReadIO>(ClientRequestContext &,
                                                                    std::shared_ptr<const hf3fs::client::RoutingInfo>,
                                                                    const std::vector<ReadIO *> &,
                                                                    const flat::UserInfo &,
                                                                    const ReadOptions &);
template CoTask<void> StorageClientImpl::processReadBatches<MultiReadIO>(
    ClientRequestContext &,
    std::shared_ptr<const hf3fs::client::RoutingInfo>,
    const std::vector<MultiReadIO *> &,
    const flat::UserInfo &,
    const ReadOptions &);

template <OpType Op>
CoTask<bool> StorageClientImpl::submitReadBatch(ClientRequestContext &requestCtx,
                                                std::shared_ptr<const hf3fs::client::RoutingInfo> routingInfo,
                                                NodeId node,
                                                const std::vector<Op *> &ops,
                                                const flat::UserInfo &userInfo,
                                                const ReadOptions &options,
                                                size_t maxOps,
                                                size_t maxBytes) {
  std::vector<ReadIO *> flattenedReads;
  std::span<ReadIO *const> reads;
  if constexpr (std::is_same_v<Op, ReadIO>) {
    reads = ops;
  } else {
    for (auto op : ops) {
      for (auto &read : op->ios) flattenedReads.push_back(&read);
    }
    reads = flattenedReads;
  }

  uint32_t flags = buildFeatureFlagsFromOptions(options.debug());
  if (options.allowReadUncommitted()) BITFLAGS_SET(flags, FeatureFlags::ALLOW_READ_UNCOMMITTED);
  if (options.updateAccessTsPrimary()) BITFLAGS_SET(flags, FeatureFlags::UPDATE_ACCESS_TS_PRIMARY);
  if (options.updateAccessTsSecondary()) BITFLAGS_SET(flags, FeatureFlags::UPDATE_ACCESS_TS_SECONDARY);

  ReadBatchParams params{routingInfo,
                         userInfo,
                         requestCtx.retryCount,
                         requestCtx.requestTimeout,
                         options.verifyChecksum() ? config_.chunk_checksum_type() : ChecksumType::NONE,
                         flags,
                         requestCtx.enableBatchReadRDMAPull,
                         config_.max_inline_read_bytes(),
                         ops.front()->affinity()};
  if (params.affinity.required) {
    params.inlineReadBytes = 0;
    if (!params.affinity.allowed ||
        (params.checksum != ChecksumType::NONE && params.checksum != ChecksumType::CRC32C)) {
      setErrorCodeOfOps(ops, Status(StorageClientCode::kInvalidArg, "unsupported GDR affinity or checksum"));
      co_return false;
    }
  }
  const size_t bytes =
      std::accumulate(ops.begin(), ops.end(), size_t{0}, [](size_t sum, auto op) { return sum + op->dataLen(); });
  const bool bypass = std::all_of(reads.begin(), reads.end(), [](auto read) { return read->inlineOnly(); }) ||
                      (params.inlineReadBytes != 0 && bytes <= params.inlineReadBytes);

  auto &perServer = readConcurrencyLimit_.getPerServerState(node);
  ReadQueue *queue = nullptr;
  ReadQueue::EnqueueResult enqueueResult;
  if (config_.traffic_control().merge_pending_read_batches() && !bypass &&
      !requestCtx.debugFlags.faultInjectionEnabled()) {
    queue = std::is_same_v<Op, ReadIO> ? &perServer.reads : &perServer.multiReads;
    enqueueResult = co_await queue->enqueue(params, reads, reads.size(), bytes, maxOps, maxBytes);
  } else {
    auto batch = std::make_shared<ReadQueue::Batch>(params, node.toUnderType(), maxOps, maxBytes);
    batch->append(reads, reads.size(), bytes);
    batch->bypassSemaphores = bypass;
    enqueueResult = {std::move(batch), true};
  }
  if (enqueueResult.sender) {
    co_await sendPendingReadBatch(requestCtx, perServer.semaphore, queue, enqueueResult.batch);
  }
  co_await enqueueResult.batch->done;
  co_return enqueueResult.batch->result.value();
}

CoTask<void> StorageClientImpl::sendPendingReadBatch(ClientRequestContext &requestCtx,
                                                     hf3fs::Semaphore &perServerSemaphore,
                                                     ReadQueue *queue,
                                                     std::shared_ptr<ReadQueue::Batch> batch) {
  bool sealed = false;
  auto send = [&]() -> CoTask<bool> {
    SemaphoreGuard perServer(perServerSemaphore);
    SemaphoreGuard global(readConcurrencyLimit_.getConcurrencySemaphore());
    const auto semWaitStart = SteadyClock::now();
    auto perServerSemWaitEnd = semWaitStart;
    if (!batch->bypassSemaphores) {
      co_await perServer.coWait();
      perServerSemWaitEnd = SteadyClock::now();
      co_await global.coWait();
    }
    const auto semWaitEnd = SteadyClock::now();
    if (queue) {
      co_await queue->seal(batch);
      sealed = true;
    }
    if (!batch->bypassSemaphores) {
      semaphore_latency_per_server.addSample(perServerSemWaitEnd - semWaitStart, requestCtx.requestTagSet);
      semaphore_latency.addSample(semWaitEnd - semWaitStart, requestCtx.requestTagSet);
    }

    std::vector<ReadIO *> reads;
    reads.reserve(batch->ops);
    for (const auto &part : batch->entries) {
      reads.insert(reads.end(), part.begin(), part.end());
    }
    if (reads.empty()) co_return false;

    co_return co_await sendReadBatch(requestCtx, NodeId(batch->node), reads, batch->params);
  };
  batch->result = co_await folly::coro::co_awaitTry(send());
  // Permit acquisition can fail before sealing. Cleanup must finish even after
  // cancellation, before followers can release their contributed buffers.
  if (queue && !sealed) {
    co_await folly::coro::co_withCancellation(folly::CancellationToken{}, queue->seal(batch));
  }
  batch->done.post();
}

// Push and explicit Pull converge here after transport completion/reclamation.
// Include failed reads in the visibility fence: DMA may already have started.
static void finishCudaReads(const std::vector<ReadIO *> &reads, ChecksumType checksum, bool injectError) {
  std::unordered_map<net::CudaContext *, std::vector<ReadIO *>> groups;
  for (auto *io : reads) {
    if (auto ctx = io->cuda()) groups[ctx].push_back(io);
  }
  for (auto &[ctx, group] : groups) {
    if (auto flushed = ctx->flushWrites(); !flushed) {
      setErrorCodeOfOps(group, flushed.error());
      continue;
    }
    std::vector<net::RDMABuf> ranges;
    for (auto *io : group) {
      if (!io->success()) continue;
      if (checksum != ChecksumType::NONE && io->resultLen()) {
        ranges.push_back(io->rdmabuf(io->resultLen()));
      }
    }
    if (ranges.empty()) continue;
    auto crcs = ctx->checksums(ranges);
    size_t i = 0;
    for (auto *io : group) {
      if (!io->success() || !io->resultLen()) continue;
      if (!crcs) {
        io->setErrorCode(crcs.error());
      } else {
        const ChecksumInfo actual{ChecksumType::CRC32C, (*crcs)[i++]};
        if (FAULT_INJECTION_POINT(injectError, true, actual != io->result.checksum)) {
          io->setErrorCode(Status(StorageClientCode::kChecksumMismatch, "GPU read checksum mismatch"));
        }
      }
    }
  }
}

CoTask<bool> StorageClientImpl::sendReadBatch(ClientRequestContext &requestCtx,
                                              NodeId nodeId,
                                              const std::vector<ReadIO *> &batchIOs,
                                              const ReadBatchParams &params) {
  auto batchReq = buildReadRequest(requestCtx,
                                   clientId_,
                                   nextRequestId_,
                                   params.checksum,
                                   params.featureFlags,
                                   params.user,
                                   batchIOs,
                                   params.inlineReadBytes);

  std::optional<net::RDMAPullReceiver::Ticket> pullTicket;
  std::vector<uint32_t> pullDestinationIds;
  if (params.rdmaPull && !BITFLAGS_CONTAIN(batchReq.featureFlags, hf3fs::storage::FeatureFlags::BYPASS_RDMAXMIT)) {
    std::vector<net::OwnedRDMADestination> destinations;
    destinations.reserve(batchIOs.size());
    for (uint32_t index = 0; index < batchIOs.size(); ++index) {
      if (!batchIOs[index]->inlineXmit && batchIOs[index]->length != 0) {
        destinations.push_back({index, net::OwnedRDMABuffer(batchIOs[index]->rdmabuf())});
        pullDestinationIds.push_back(index);
      }
    }
    if (!destinations.empty()) {
      auto ticketResult = messenger_.rdmaPullReceiver().prepareOwnedExplicit(std::move(destinations));
      if (UNLIKELY(!ticketResult)) {
        setErrorCodeOfOps(batchIOs, ticketResult.error());
        co_return false;
      }
      pullTicket.emplace(std::move(*ticketResult));
      batchReq.rdmaPull = pullTicket->request();
      // Pull requests cannot also expose legacy RDMA Write buffers. This includes valid
      // zero-length remote buffers, which intentionally have no pull destination.
      for (auto &payload : batchReq.payloads) {
        payload.rdmabuf = {};
      }
      for (auto index : pullDestinationIds) {
        batchReq.payloads[index].flags |= ReadFlags::RDMAPULL;
      }
    }
  }

  auto sent = co_await folly::coro::co_awaitTry(
      sendBatchRequest<ReadIO, BatchReadReq, BatchReadRsp, &StorageMessenger::batchRead>(
          messenger_,
          requestCtx,
          params.routingInfo,
          nodeId,
          batchReq,
          batchIOs,
          [&](BatchReadRsp &rsp) {
            return finishBatchReadRDMAPull(pullTicket,
                                           rsp,
                                           pullDestinationIds,
                                           config_.net_client().rdma_pull().reclaim_timeout());
          }));
  // A completed pull clears its ticket; reclaim any unfinished pull before returning or throwing.
  if (pullTicket && pullTicket->request().valid()) {
    co_await pullTicket->cancelAndTakeOwned(config_.net_client().rdma_pull().reclaim_timeout());
  }
  // Inline payloads always target CPU buffers. Reject short or inconsistent
  // responses before copying or hashing any bytes outside their view.
  bool gpuWork = params.affinity.required && params.checksum != ChecksumType::NONE;
  for (auto *io : batchIOs) {
    if (params.affinity.required && !gpuWork && io->cuda()) gpuWork = io->cuda()->needsFlush();
    if (!io->success()) continue;
    auto &payload = io->result.allocatedBuf.data;
    if (io->resultLen() > io->length || (io->quorum && io->resultLen() != io->length) ||
        (io->inlineXmit && payload.size() != io->resultLen()) || (!payload.empty() && io->cuda())) {
      io->setErrorCode(Status(StorageClientCode::kProtocolMismatch, "invalid read length"));
    } else if (io->inlineXmit && io->data && io->resultLen()) {
      io->setData(payload.data(), payload.size());
    }
  }

  if (gpuWork || params.checksum != ChecksumType::NONE) {
    auto finish = [&] {
      auto injectError = requestCtx.debugFlags.injectClientError();
      if (gpuWork) finishCudaReads(batchIOs, params.checksum, injectError);
      if (params.checksum == ChecksumType::NONE) return;
      for (auto *io : batchIOs) {
        if (!io->cuda() && io->resultLen()) io->verifyChecksum(injectError);
      }
    };
    bool offload = gpuWork || requestCtx.clientConfig.offload_checksum_computation();
    co_await folly::coro::co_withCancellation(folly::CancellationToken{}, maybeOffloadToBgPool(offload, finish));
  }
  co_return bool(std::move(sent).value());
}

// read operation

CoTryTask<void> StorageClientImpl::batchRead(std::span<ReadIO> readIOs,
                                             const flat::UserInfo &userInfo,
                                             const ReadOptions &options,
                                             std::vector<ReadIO *> *failedIOs) {
  SemaphoreGuard userCallGuard(readConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::batchRead,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  readIOs.size());
  std::vector<ReadIO *> readIOPtrs = createVectorOfPtrsFromOps(readIOs);
  std::vector<ReadIO *> failedIOVec;
  if (failedIOs == nullptr) failedIOs = &failedIOVec;
  co_return co_await batchReadWithRetry(requestCtx, readIOPtrs, effectiveUserInfo(userInfo), options, *failedIOs);
}

CoTryTask<void> StorageClientImpl::batchReadWithRetry(ClientRequestContext &requestCtx,
                                                      const std::vector<ReadIO *> &readIOs,
                                                      const flat::UserInfo &userInfo,
                                                      const ReadOptions &options,
                                                      std::vector<ReadIO *> &failedIOs) {
  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<ReadIO *> &ops) -> auto {
    return batchReadWithoutRetry(requestCtx, ops, userInfo, options);
  };

  bool ok = validateDataRange(readIOs,
                              config_.traffic_control().read().max_batch_bytes(),
                              config_.check_overlapping_read_buffers());

  if (!ok) {
    XLOGF(ERR, "Found invalid IOs in {} read IOs", readIOs.size());
    goto exit;
  }

  co_await sendOpsWithRetry<ReadIO>(requestCtx, readIOs, sendOps, config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(readIOs, failedIOs, requestCtx);
  reportNumFailedOps(failedIOs, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchReadWithoutRetry(ClientRequestContext &requestCtx,
                                                         const std::vector<ReadIO *> &readIOs,
                                                         const flat::UserInfo &userInfo,
                                                         const ReadOptions &options) {
  // collect target/chain infos
  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::LoadBalance);

  auto routingStart = hf3fs::SteadyClock::now();
  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, readIOs);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));
  routing_latency.addSample(hf3fs::SteadyClock::now() - routingStart, requestCtx.requestTagSet);

  co_await processReadBatches(requestCtx, routingInfo, targetedOps, userInfo, options);

  co_return Void{};
}

CoTryTask<void> StorageClientImpl::read(ReadIO &readIO, const flat::UserInfo &userInfo, const ReadOptions &options) {
  std::span<ReadIO> readIOs(&readIO, 1);
  co_return co_await batchRead(readIOs, userInfo, options);
}

// write operation

CoTryTask<void> StorageClientImpl::batchWrite(std::span<WriteIO> writeIOs,
                                              const flat::UserInfo &userInfo,
                                              const WriteOptions &options,
                                              std::vector<WriteIO *> *failedIOs) {
  SemaphoreGuard userCallGuard(writeConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::batchWrite,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  writeIOs.size());
  std::vector<WriteIO *> writeIOPtrs = createVectorOfPtrsFromOps(writeIOs);
  std::vector<WriteIO *> failedIOVec;
  if (failedIOs == nullptr) failedIOs = &failedIOVec;
  co_return co_await batchWriteWithRetry(requestCtx, writeIOPtrs, effectiveUserInfo(userInfo), options, *failedIOs);
}

CoTryTask<void> StorageClientImpl::batchWriteWithRetry(ClientRequestContext &requestCtx,
                                                       const std::vector<WriteIO *> &writeIOs,
                                                       const flat::UserInfo &userInfo,
                                                       const WriteOptions &options,
                                                       std::vector<WriteIO *> &failedIOs) {
  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<WriteIO *> &ops) -> auto {
    return batchWriteWithoutRetry(requestCtx, ops, userInfo, options);
  };

  bool ok = validateDataRange(writeIOs,
                              config_.traffic_control().write().max_batch_bytes(),
                              config_.check_overlapping_write_buffers());

  if (!ok) {
    XLOGF(ERR, "Found invalid IOs in {} write IOs", writeIOs.size());
    goto exit;
  }

  co_await sendOpsWithRetry<WriteIO>(requestCtx, writeIOs, sendOps, config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(writeIOs, failedIOs, requestCtx);
  reportNumFailedOps(failedIOs, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchWriteWithoutRetry(ClientRequestContext &requestCtx,
                                                          const std::vector<WriteIO *> &writeIOs,
                                                          const flat::UserInfo &userInfo,
                                                          const WriteOptions &options) {
  // collect target/chain infos

  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto routingStart = hf3fs::SteadyClock::now();
  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedIOs = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, writeIOs);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));
  routing_latency.addSample(hf3fs::SteadyClock::now() - routingStart, requestCtx.requestTagSet);

  // select storage target for each IO and group by node id

  auto batchingStart = hf3fs::SteadyClock::now();
  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedIOs,
                                     config_.traffic_control().write().max_batch_size(),
                                     config_.traffic_control().write().max_batch_bytes(),
                                     config_.traffic_control().write().random_shuffle_requests(),
                                     config_.traffic_control().write().batch_packing_mode());
  batching_latency.addSample(hf3fs::SteadyClock::now() - batchingStart, requestCtx.requestTagSet);

  // create batch read request and communicate with storage service
  const bool reallocateChannel = config_.traffic_control().reallocate_channel();

  auto batchesReadyTime = hf3fs::SteadyClock::now();
  auto sendReq =
      [&, this](size_t batchIndex, const NodeId &nodeId, const std::vector<WriteIO *> &batchIOs) -> CoTask<bool> {
    batch_queue_latency.addSample(hf3fs::SteadyClock::now() - batchesReadyTime, requestCtx.requestTagSet);
    auto semWaitStart = hf3fs::SteadyClock::now();
    SemaphoreGuard perServerReq(writeConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();
    auto perServerSemWaitEnd = hf3fs::SteadyClock::now();

    SemaphoreGuard concurrentReq(writeConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();
    auto semWaitEnd = hf3fs::SteadyClock::now();
    semaphore_latency_per_server.addSample(perServerSemWaitEnd - semWaitStart, requestCtx.requestTagSet);
    semaphore_latency.addSample(semWaitEnd - semWaitStart, requestCtx.requestTagSet);

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batchIOs)) {
      setErrorCodeOfOps(batchIOs, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    if (!allocateChannelsForOps(chanAllocator_, batchIOs, reallocateChannel)) {
      XLOGF(WARN,
            "Cannot allocate channel ids for {} write IOs, first IO {}",
            batchIOs.size(),
            fmt::ptr(batchIOs.front()));
      setErrorCodeOfOps(batchIOs, Status(StorageClientCode::kResourceBusy));
      co_return false;
    }

    auto statusCode =
        co_await sendWriteRequestsSequentially(requestCtx, batchIOs, routingInfo, nodeId, userInfo, options);

    if (reallocateChannel) releaseChannelsForOps(chanAllocator_, batchIOs);
    co_return bool(statusCode);
  };

  co_await processBatches<WriteIO>(requestCtx, batches, sendReq, config_.traffic_control().write());

  co_return Void{};
}

template <IOType IO>
static void selectWriteBatchTransmission(const ClientRequestContext &requestCtx, std::span<IO *const> ops) {
  size_t requestedBytes = 0;
  for (auto op : ops) requestedBytes += op->dataLen();
  const auto maxInlineWriteBytes = requestCtx.clientConfig.max_inline_write_bytes();
  const bool inlineSmallPayload = maxInlineWriteBytes > 0 && maxInlineWriteBytes >= requestedBytes;
  for (auto op : ops) {
    op->inlineXmit = op->canInline(inlineSmallPayload);
  }
}

// Transmission is selected before admission and reused when constructing the request.
static bool isInlineXmitOnly(std::span<UpdateOp *const> ops) {
  return std::all_of(ops.begin(), ops.end(), [](const auto op) {
    return op->updateType != UpdateType::WRITE || op->inlineXmit;
  });
}

CoTryTask<void> StorageClientImpl::sendWriteRequest(ClientRequestContext &requestCtx,
                                                    WriteIO *writeIO,
                                                    const hf3fs::flat::NodeInfo &nodeInfo,
                                                    const flat::UserInfo &userInfo,
                                                    const WriteOptions &options) {
  // create write request and communicate with storage service

  hf3fs::storage::VersionedChainId vChainId{writeIO->routingTarget.chainId,
                                            hf3fs::storage::ChainVer(writeIO->routingTarget.chainVer)};
  hf3fs::storage::GlobalKey key{vChainId, hf3fs::storage::ChunkId(writeIO->chunkId)};

  bytes_per_operation.addSample(writeIO->length, requestCtx.requestTagSet);
  bytes_per_request.addSample(writeIO->length, requestCtx.requestTagSet);
  ops_per_request.addSample(1, requestCtx.requestTagSet);

  if (options.verifyChecksum() && writeIO->cuda()) {
    if (writeIO->checksum.type != ChecksumType::CRC32C || config_.chunk_checksum_type() != ChecksumType::CRC32C) {
      writeIO->setErrorCode(Status(StorageClientCode::kInvalidArg, "CUDA write requires a precomputed CRC32C"));
      co_return makeError(writeIO->status());
    }
  } else if (options.verifyChecksum()) {
    co_await maybeOffloadToBgPool(requestCtx.clientConfig.offload_checksum_computation(), [&]() {
      writeIO->computeChecksum(config_.chunk_checksum_type(), requestCtx.debugFlags.injectClientError());
    });
  }

  hf3fs::storage::RequestId requestId(writeIO->requestId);
  hf3fs::storage::MessageTag tag{clientId_, requestId, writeIO->routingTarget.channel};
  uint32_t featureFlags = buildFeatureFlagsFromOptions(options);
  if (requestCtx.enableWriteRDMABufferCheck) {
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::CHECK_RDMA_BUFFER);
  }

  selectWriteBatchTransmission<WriteIO>(requestCtx, {&writeIO, 1});

  net::RDMARemoteBuf rdmabuf;
  UInt8Vector inlinebuf;

  if (writeIO->inlineXmit) {
    inlinebuf = UInt8Vector(writeIO->data, writeIO->length);
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::INLINEXMIT_ONLY);
  } else {
    size_t offset = writeIO->buffer->offsetOf(writeIO->data);
    rdmabuf = writeIO->buffer->toRemoteBuf(offset, writeIO->length);
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::RDMAXMIT_ONLY);
  }

  hf3fs::storage::UpdateIO payload{writeIO->offset,
                                   writeIO->length,
                                   writeIO->chunkSize,
                                   key,
                                   rdmabuf,
                                   hf3fs::storage::ChunkVer(0) /*updateVer*/,
                                   UpdateType::WRITE,
                                   writeIO->checksum,
                                   inlinebuf,
                                   writeIO->expectedTag,
                                   writeIO->desiredTag,
                                   writeIO->flags};

  hf3fs::storage::WriteReq request{payload, tag, requestCtx.retryCount, userInfo, featureFlags, requestCtx.debugFlags};

  auto response =
      co_await callMessengerMethod<WriteReq, WriteRsp, &StorageMessenger::write>(getStorageMessengerForUpdates(),
                                                                                 requestCtx,
                                                                                 nodeInfo,
                                                                                 request,
                                                                                 writeIO->affinity());

  if (!response) {
    XLOGF(ERR,
          "Cannot communicate with node {}, error: {}, usercall: #{}, write key: {}",
          nodeInfo.app.nodeId,
          response.error(),
          requestCtx.userCallId,
          key);
    writeIO->setErrorCode(response.error());
    co_return Void{};
  }

  writeIO->setResult(std::move(response->result));

  co_return Void{};
}

template <>
typename hf3fs::storage::WriteReq buildBatchRequest(const ClientRequestContext &requestCtx,
                                                    const ClientId &clientId,
                                                    std::atomic_uint64_t & /*nextRequestId*/,
                                                    const StorageClient::Config & /*config*/,
                                                    const WriteOptions &options,
                                                    const flat::UserInfo &userInfo,
                                                    const std::vector<UpdateOp *> &ops) {
  UpdateIO payloadHead{};
  UpdateIO *payloadTail = nullptr;

  size_t requestedBytes = 0;
  for (auto &op : ops) requestedBytes += op->dataLen();

  size_t numInlineXmitOps = 0;

  for (auto op : ops) {
    VersionedChainId vChainId{op->routingTarget.chainId, ChainVer(op->routingTarget.chainVer)};
    GlobalKey key{vChainId, ChunkId(op->chunkId)};

    net::RDMARemoteBuf rdmabuf;
    UInt8Vector inlinebuf;

    if (op->updateType == UpdateType::WRITE) {
      if (op->inlineXmit) {
        inlinebuf = UInt8Vector(op->data, op->length);
        numInlineXmitOps++;
      } else {
        size_t offset = op->buffer->offsetOf(op->data);
        rdmabuf = op->buffer->toRemoteBuf(offset, op->length);
      }
    } else {
      if (op->updateType == UpdateType::READ_LOCK && !op->expectedInlineData().empty()) {
        const auto expectedData = op->expectedInlineData();
        inlinebuf.data.assign(expectedData.begin(), expectedData.end());
      }
      numInlineXmitOps++;
    }

    UpdateIO current{op->offset,
                     op->length,
                     op->chunkSize,
                     key,
                     rdmabuf,
                     ChunkVer(0) /*updateVer*/,
                     op->updateType,
                     op->checksum,
                     inlinebuf,
                     op->expectedTag,
                     op->desiredTag,
                     op->flags,
                     {} /*next*/,
                     UpdateIOTag{op->requestId, op->routingTarget.channel},
                     op->maxAccessTimestamp,
                     op->accessTimestamp};

    list_concat(payloadHead, payloadTail, std::move(current));
  }

  bytes_per_request.addSample(requestedBytes, requestCtx.requestTagSet);
  ops_per_request.addSample(ops.size(), requestCtx.requestTagSet);

  auto firstOp = ops.front();
  RequestId requestId(firstOp->requestId);
  MessageTag tag{clientId, requestId, firstOp->routingTarget.channel};
  uint32_t featureFlags = buildFeatureFlagsFromOptions(options);
  if (requestCtx.enableWriteRDMABufferCheck) {
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::CHECK_RDMA_BUFFER);
  }

  if (numInlineXmitOps == 0) {
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::RDMAXMIT_ONLY);
  } else if (isInlineXmitOnly(ops)) {
    BITFLAGS_SET(featureFlags, hf3fs::storage::FeatureFlags::INLINEXMIT_ONLY);
  }

  return WriteReq{payloadHead, tag, requestCtx.retryCount, userInfo, featureFlags, requestCtx.debugFlags};
}

template <>
CoTryTask<WriteRsp> StorageClientImpl::sendBatchRequest<UpdateOp, WriteReq, WriteRsp, &StorageMessenger::write>(
    StorageMessenger &messenger,
    ClientRequestContext &requestCtx,
    std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo,
    const NodeId &nodeId,
    const WriteReq &batchReq,
    const std::vector<UpdateOp *> &ops,
    std::function<CoTryTask<void>(WriteRsp &)> beforeCommit) {
  boost::ignore_unused(beforeCommit);
  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    setErrorCodeOfOps(ops, nodeInfo.error());
    co_return makeError(nodeInfo.error());
  }

  auto startTime = hf3fs::SteadyClock::now();
  auto response = co_await callMessengerMethod<WriteReq, WriteRsp, &StorageMessenger::write>(messenger,
                                                                                             requestCtx,
                                                                                             *nodeInfo,
                                                                                             batchReq,
                                                                                             batchAffinity(ops));

  if (!response) {
    XLOGF(ERR,
          "Cannot communicate with node {}, error: {}, usercall: #{}, routing target: {}, first chunk: {}",
          nodeInfo->app.nodeId,
          response.error(),
          requestCtx.userCallId,
          ops[0]->routingTarget,
          ops[0]->chunkRange());
    setErrorCodeOfOps(ops, response.error());
    co_return makeError(response.error());
  }

  size_t rdmaTxBytes = 0;
  size_t inlineTxBytes = 0;
  size_t rdmaTxOps = 0;
  size_t inlineTxOps = 0;
  size_t totalDataLen = 0;
  size_t totalNumChunks = 0;
  std::map<UpdateType, size_t> numChunksByType;

  const auto &rdmaTxTagSet = requestCtx.rdmaTxTagSet;
  const auto &inlineTxTagSet = requestCtx.inlineTxTagSet;
  auto rdmabuf_bytes_per_operation = bytes_per_operation.getRecoderWithTag(rdmaTxTagSet);
  auto inline_bytes_per_operation = bytes_per_operation.getRecoderWithTag(inlineTxTagSet);

  status_code_t firstError = StatusCode::kOK;
  size_t numSucceeded = 0;
  size_t numResults = 0;

  CopyablePtr<IOResult> remainingResults = std::make_unique<IOResult>(std::move(response->result));
  while (remainingResults) {
    auto result = std::move(remainingResults);
    remainingResults = std::move(result->next);
    if (numResults++ >= ops.size()) {
      continue;  // count remaining results but skip processing to avoid OOB access
    }

    auto op = ops[numResults - 1];
    op->setResult(std::move(*result));

    XLOGF_IF(DFATAL,
             op->statusCode() == StorageClientCode::kDuplicateUpdate,
             "[BUG] Operation {} {} has an unexpected status code: {}, routing target: {}",
             fmt::ptr(op),
             op->requestId,
             op->statusCode(),
             op->routingTarget);

    if (op->statusCode() == StatusCode::kOK) {
      numSucceeded++;
    } else if (firstError == StatusCode::kOK) {
      firstError = op->statusCode();
    }
  }

  if (numResults != ops.size()) {
    XLOGF(DFATAL,
          "[BUG] Number of results {} does not match number of operations {} in the response from node {}, first "
          "error: {}, first chunk: {}",
          numResults,
          ops.size(),
          nodeId,
          firstError,
          ops[0]->chunkRange());
    Status errorCode(StorageClientCode::kFoundBug, "Mismatched number of results returned from server");
    setErrorCodeOfOps(ops, errorCode);
    co_return makeError(errorCode);
  }

  // The server must return either all-success or all-failure for a batch.
  bool allSucceeded = (numSucceeded == numResults);
  bool allFailed = (numSucceeded == 0);

  if (!allSucceeded && !allFailed) {
    XLOGF(DFATAL,
          "[BUG] Batch write got partial results: {}/{} ops succeeded, first error: {}, first chunk: {}",
          numSucceeded,
          numResults,
          firstError,
          ops[0]->chunkRange());
    Status errorCode(StorageClientCode::kFoundBug, "Partial success returned from server");
    setErrorCodeOfOps(ops, errorCode);
    co_return makeError(errorCode);
  }

  if (allFailed)
    co_return makeError(firstError);
  else
    releaseChannelsForOps(chanAllocator_, ops);

  for (size_t opIdx = 0; opIdx < ops.size(); ++opIdx) {
    auto op = ops[opIdx];
    XLOGF_IF(INFO,
             requestCtx.retryCount > 0,
             "Write IO #{} {} with id {} done, #{} retry, routing target: {}, chunk id: {}",
             opIdx,
             fmt::ptr(op),
             op->requestId,
             requestCtx.retryCount,
             op->routingTarget,
             op->chunkId);

    auto opResultLen = op->resultLen();
    auto opNumChunks = op->numProcessedChunks();
    totalDataLen += opResultLen;
    totalNumChunks += opNumChunks;
    numChunksByType[op->updateType] += opNumChunks;

    if (op->inlineXmit) {
      inlineTxOps++;
      inlineTxBytes += opResultLen;
      inline_bytes_per_operation->addSample(opResultLen);
    } else {
      rdmaTxOps++;
      rdmaTxBytes += opResultLen;
      rdmabuf_bytes_per_operation->addSample(opResultLen);
    }
  }

  Duration elapsedTime(hf3fs::SteadyClock::now() - startTime);
  double bytesPerSec = requestCtx.computeBandwidth(totalDataLen, elapsedTime);
  if (bytesPerSec > 0.0) request_bw.addSample(bytesPerSec, requestCtx.requestTagSet);

  reportTxMetrics(requestCtx,
                  totalNumChunks,
                  totalDataLen,
                  rdmaTxTagSet,
                  rdmaTxOps,
                  rdmaTxBytes,
                  inlineTxTagSet,
                  inlineTxOps,
                  inlineTxBytes);

  for (const auto &[updateType, numChunks] : numChunksByType) {
    const auto updateTypeStr = magic_enum::enum_name(updateType);
    const auto updateTypeTagSet = requestCtx.requestTagSet.newTagSet(monitor::TagKey::kTag, updateTypeStr);
    const auto userUpdateTypeTagSet = requestCtx.userTagSet.newTagSet(monitor::TagKey::kTag, updateTypeStr);
    num_processed_chunks.addSample(numChunks, updateTypeTagSet);
    num_processed_chunks_per_user.addSample(numChunks, userUpdateTypeTagSet);
  }

  co_return response;
}

CoTryTask<void> StorageClientImpl::sendWriteRequestsSequentially(
    ClientRequestContext &requestCtx,
    const std::vector<WriteIO *> &writeIOs,
    std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo,
    NodeId nodeId,
    const flat::UserInfo &userInfo,
    const WriteOptions &options) {
  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    setErrorCodeOfOps(writeIOs, nodeInfo.error());
    co_return makeError(nodeInfo.error());
  }

  size_t rdmaTxBytes = 0;
  size_t inlineTxBytes = 0;
  size_t rdmaTxOps = 0;
  size_t inlineTxOps = 0;
  size_t totalDataLen = 0;
  size_t totalNumChunks = 0;

  const auto &rdmaTxTagSet = requestCtx.rdmaTxTagSet;
  const auto &inlineTxTagSet = requestCtx.inlineTxTagSet;
  auto rdmabuf_bytes_per_operation = bytes_per_operation.getRecoderWithTag(rdmaTxTagSet);
  auto inline_bytes_per_operation = bytes_per_operation.getRecoderWithTag(inlineTxTagSet);

  status_code_t firstError = StatusCode::kOK;
  auto startTime = hf3fs::SteadyClock::now();

  for (auto &writeIO : writeIOs) {
    co_await sendWriteRequest(requestCtx, writeIO, *nodeInfo, userInfo, options);

    XLOGF_IF(DFATAL,
             writeIO->statusCode() == StorageClientCode::kDuplicateUpdate,
             "[BUG] Operation {} {} has an unexpected status code: {}, routing target: {}",
             fmt::ptr(writeIO),
             writeIO->requestId,
             writeIO->statusCode(),
             writeIO->routingTarget);

    if (writeIO->statusCode() == StatusCode::kOK) {
      XLOGF_IF(INFO,
               requestCtx.retryCount > 0,
               "Write IO {} with id {} done, #{} retry, routing target: {}, chunk id: {}",
               fmt::ptr(writeIO),
               writeIO->requestId,
               requestCtx.retryCount,
               writeIO->routingTarget,
               writeIO->chunkId);

      auto opResultLen = writeIO->resultLen();
      auto opNumChunks = writeIO->numProcessedChunks();
      totalDataLen += opResultLen;
      totalNumChunks += opNumChunks;
      releaseChannelsForOp(chanAllocator_, writeIO);

      if (writeIO->inlineXmit) {
        inlineTxOps++;
        inlineTxBytes += opResultLen;
        inline_bytes_per_operation->addSample(opResultLen);
      } else {
        rdmaTxOps++;
        rdmaTxBytes += opResultLen;
        rdmabuf_bytes_per_operation->addSample(opResultLen);
      }
    } else {
      firstError = writeIO->statusCode();
      break;
    }
  }

  Duration elapsedTime(hf3fs::SteadyClock::now() - startTime);
  double bytesPerSec = requestCtx.computeBandwidth(totalDataLen, elapsedTime);
  if (bytesPerSec > 0.0) request_bw.addSample(bytesPerSec, requestCtx.requestTagSet);

  reportTxMetrics(requestCtx,
                  totalNumChunks,
                  totalDataLen,
                  rdmaTxTagSet,
                  rdmaTxOps,
                  rdmaTxBytes,
                  inlineTxTagSet,
                  inlineTxOps,
                  inlineTxBytes);

  if (firstError == StatusCode::kOK) {
    co_return Void{};
  } else {
    co_return makeError(firstError);
  }
}

CoTryTask<void> StorageClientImpl::write(WriteIO &writeIO,
                                         const flat::UserInfo &userInfo,
                                         const WriteOptions &options) {
  std::span<WriteIO> writeIOs(&writeIO, 1);
  co_return co_await batchWrite(writeIOs, userInfo, options);
}

// query last chunk

template <OpType Op>
std::vector<Op *> validateChunkIdRange(const std::vector<Op *> &ops) {
  std::vector<Op *> validOps;
  validOps.reserve(ops.size());

  for (size_t opIndex = 0; opIndex < ops.size(); opIndex++) {
    auto op = ops[opIndex];
    bool timestampRange = false;
    if constexpr (std::is_same_v<Op, ListChunksOp>) {
      timestampRange = op->timestampRange.has_value();
    }
    if (!timestampRange) {
      if (auto valid = validateChunkIdRangeEncoding(op->range); !valid) {
        op->setErrorCode(std::move(valid.error()));
        continue;
      }
    }
    if constexpr (std::is_same_v<Op, QueryLastChunkOp>) {
      if (op->range.begin.isOrdered() && op->range.begin < op->range.end &&
          op->range.end != op->range.begin.rangeEndForCurrentChunk()) {
        op->setErrorCode(
            Status(StatusCode::kInvalidArg, "queryLastChunk does not support ordered chunk ID ranges; use listChunks"));
        continue;
      }
    }
    if ((!timestampRange && op->range.begin > op->range.end) || op->range.maxNumChunkIdsToProcess == 0) {
      XLOGF(ERR,
            "#{}/{} Invalid chunk id range: begin {} > end {} or maxNumChunkIdsToProcess {} == 0",
            opIndex + 1,
            ops.size(),
            op->range.begin,
            op->range.end,
            op->range.maxNumChunkIdsToProcess);
      op->setErrorCode(Status(StorageClientCode::kInvalidArg));
    } else {
      validOps.push_back(op);
    }
  }

  return validOps;
}

CoTryTask<void> StorageClientImpl::queryLastChunk(std::span<QueryLastChunkOp> ops,
                                                  const flat::UserInfo &userInfo,
                                                  const ReadOptions &options,
                                                  std::vector<QueryLastChunkOp *> *failedOps) {
  SemaphoreGuard userCallGuard(queryConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::queryLastChunk,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  ops.size());

  auto opsPtrs = createVectorOfPtrsFromOps(ops);

  std::vector<QueryLastChunkOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<QueryLastChunkOp *> &ops) -> auto {
    return queryLastChunkWithoutRetry(requestCtx, ops, effectiveUserInfo(userInfo), options);
  };

  auto validOps = validateChunkIdRange(opsPtrs);

  if (validOps.empty()) {
    XLOGF(ERR, "Empty list of ops: all the {} query ops are invalid", opsPtrs.size());
    goto exit;
  }

  co_await sendOpsWithRetry<QueryLastChunkOp>(requestCtx,
                                              validOps,
                                              sendOps,
                                              config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(opsPtrs, *failedOps, requestCtx);
  reportNumFailedOps(*failedOps, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::queryLastChunkWithoutRetry(ClientRequestContext &requestCtx,
                                                              const std::vector<QueryLastChunkOp *> &ops,
                                                              const flat::UserInfo &userInfo,
                                                              const ReadOptions &options) {
  // collect target/chain infos

  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, ops);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));

  // select head target for each operation and group by node id

  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedOps,
                                     config_.traffic_control().query().max_batch_size(),
                                     SIZE_MAX,
                                     config_.traffic_control().query().random_shuffle_requests(),
                                     config_.traffic_control().query().batch_packing_mode());

  // create batch request and communicate with storage service

  auto sendReq = [&, this](size_t batchIndex,
                           const NodeId &nodeId,
                           const std::vector<QueryLastChunkOp *> &batchOps) -> CoTask<bool> {
    SemaphoreGuard perServerReq(queryConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();

    SemaphoreGuard concurrentReq(queryConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batchOps)) {
      setErrorCodeOfOps(batchOps, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    auto batchReq = buildBatchRequest<QueryLastChunkOp, QueryLastChunkReq>(requestCtx,
                                                                           clientId_,
                                                                           nextRequestId_,
                                                                           config_,
                                                                           options,
                                                                           userInfo,
                                                                           batchOps);

    auto response = co_await sendBatchRequest<QueryLastChunkOp,
                                              QueryLastChunkReq,
                                              QueryLastChunkRsp,
                                              &StorageMessenger::queryLastChunk>(messenger_,
                                                                                 requestCtx,
                                                                                 routingInfo,
                                                                                 nodeId,
                                                                                 batchReq,
                                                                                 batchOps);

    co_return bool(response);
  };

  co_await processBatches<QueryLastChunkOp>(requestCtx, batches, sendReq, config_.traffic_control().query());

  co_return Void{};
}

// remove chunks

CoTryTask<void> StorageClientImpl::removeChunks(std::span<RemoveChunksOp> ops,
                                                const flat::UserInfo &userInfo,
                                                const WriteOptions &options,
                                                std::vector<RemoveChunksOp *> *failedOps) {
  SemaphoreGuard userCallGuard(removeConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::removeChunks,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  ops.size());

  auto opsPtrs = createVectorOfPtrsFromOps(ops);
  std::vector<RemoveChunksOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<RemoveChunksOp *> &ops) -> auto {
    return removeChunksWithoutRetry(requestCtx, ops, effectiveUserInfo(userInfo), options);
  };

  auto validOps = validateChunkIdRange(opsPtrs);

  // [id, id.rangeEndForCurrentChunk()) removes exactly id. With byte-inverted metadata
  // keys, a descending scan from this upper bound can skip id. Route point removes
  // through the update path to avoid a range scan.
  std::vector<RemoveChunksOp *> pointOps;
  std::vector<RemoveChunksOp *> rangeOps;
  for (auto op : validOps) {
    if (op->range.end == op->range.begin.rangeEndForCurrentChunk()) {
      pointOps.push_back(op);
    } else {
      rangeOps.push_back(op);
    }
  }

  if (validOps.empty()) {
    XLOGF(ERR, "Empty list of ops: all the {} remove ops are invalid", opsPtrs.size());
    goto exit;
  }

  if (!pointOps.empty()) {
    co_await removePointChunks(pointOps, effectiveUserInfo(userInfo), options);
  }

  if (!rangeOps.empty()) {
    co_await sendOpsWithRetry<RemoveChunksOp>(requestCtx,
                                              rangeOps,
                                              sendOps,
                                              config_.retry().mergeWith(options.retry()));
  }

exit:
  collectFailedOps(opsPtrs, *failedOps, requestCtx);
  reportNumFailedOps(*failedOps, requestCtx);
  co_return Void{};
}

// Remove exactly one chunk per op via the update path (UpdateType::REMOVE), like
// KeyStore::batchRemove.  Unlike the range-remove RPC this needs no server-side range scan, so it
// is exact in every chunk id namespace, including variable-length ones where a longer id may
// extend the target id.
CoTryTask<void> StorageClientImpl::removePointChunks(const std::vector<RemoveChunksOp *> &ops,
                                                     const flat::UserInfo &userInfo,
                                                     const WriteOptions &options) {
  std::vector<UpdateOp> removeUpdates;
  removeUpdates.reserve(ops.size());
  for (auto op : ops) {
    removeUpdates.push_back(createRemoveUpdate(op->chainId(),
                                               op->range.begin,
                                               op->flags,
                                               op->expectedEtag,
                                               op->maxAccessTimestamp,
                                               op->userCtx));
  }

  // One MultiUpdateIO per remove keeps each op an independent retry unit; the spans borrow
  // elements from removeUpdates.
  std::vector<MultiUpdateIO> multiUpdates;
  multiUpdates.reserve(removeUpdates.size());
  for (auto &removeUpdate : removeUpdates) {
    multiUpdates.push_back(createMultiUpdateIO(std::span<UpdateOp>(&removeUpdate, 1)));
  }

  co_await batchMultiUpdate(std::span<MultiUpdateIO>(multiUpdates), userInfo, options);

  for (size_t i = 0; i < ops.size(); i++) {
    auto &removeUpdate = removeUpdates[i];
    if (removeUpdate.success()) {
      // Removing an absent chunk succeeds with a NONE checksum; a range remove reports such a
      // chunk as 0 chunks removed, so mirror that here.
      uint32_t numRemoved = removeUpdate.result.checksum.type != ChecksumType::NONE ? 1 : 0;
      ops[i]->result = RemoveChunksResult(Void{}, numRemoved, false /*moreChunksInRange*/);
    } else {
      ops[i]->result = RemoveChunksResult(removeUpdate.status());
    }
  }

  co_return Void{};
}

CoTryTask<void> StorageClientImpl::removeChunksWithoutRetry(ClientRequestContext &requestCtx,
                                                            const std::vector<RemoveChunksOp *> &ops,
                                                            const flat::UserInfo &userInfo,
                                                            const WriteOptions &options) {
  // collect target/chain infos

  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, ops);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));

  // select head target for each operation and group by node id

  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedOps,
                                     config_.traffic_control().remove().max_batch_size(),
                                     SIZE_MAX,
                                     config_.traffic_control().remove().random_shuffle_requests(),
                                     config_.traffic_control().remove().batch_packing_mode());

  // create batch request and communicate with storage service

  auto sendReq = [&, this](size_t batchIndex,
                           const NodeId &nodeId,
                           const std::vector<RemoveChunksOp *> &batchOps) -> CoTask<bool> {
    SemaphoreGuard perServerReq(removeConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();

    SemaphoreGuard concurrentReq(removeConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batchOps)) {
      setErrorCodeOfOps(batchOps, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    if (!allocateChannelsForOps(chanAllocator_, batchOps, true /*reallocate*/)) {
      XLOGF(WARN, "Cannot allocate channel ids for {} ops, first op {}", batchOps.size(), fmt::ptr(batchOps.front()));
      setErrorCodeOfOps(batchOps, Status(StorageClientCode::kResourceBusy));
      co_return false;
    }

    auto batchReq = buildBatchRequest<RemoveChunksOp, RemoveChunksReq>(requestCtx,
                                                                       clientId_,
                                                                       nextRequestId_,
                                                                       config_,
                                                                       options,
                                                                       userInfo,
                                                                       batchOps);

    auto response =
        co_await sendBatchRequest<RemoveChunksOp, RemoveChunksReq, RemoveChunksRsp, &StorageMessenger::removeChunks>(
            getStorageMessengerForUpdates(),
            requestCtx,
            routingInfo,
            nodeId,
            batchReq,
            batchOps);

    // always release channels for remove ops regardless of success or failure,
    // since we would reallocate channels in next retry
    releaseChannelsForOps(chanAllocator_, batchOps);
    co_return bool(response);
  };

  co_await processBatches<RemoveChunksOp>(requestCtx, batches, sendReq, config_.traffic_control().remove());

  co_return Void{};
}

// truncate chunks

std::vector<TruncateChunkOp *> validateChunkSize(const std::vector<TruncateChunkOp *> &ops) {
  std::vector<TruncateChunkOp *> validOps;
  validOps.reserve(ops.size());

  for (size_t opIndex = 0; opIndex < ops.size(); opIndex++) {
    auto op = ops[opIndex];
    if (op->chunkLen > op->chunkSize) {
      XLOGF(ERR,
            "#{}/{} Invalid chunk length/size: length {} > size {}",
            opIndex + 1,
            ops.size(),
            op->chunkLen,
            op->chunkSize);
      op->setErrorCode(Status(StorageClientCode::kInvalidArg));
    } else {
      validOps.push_back(op);
    }
  }

  return validOps;
}

CoTryTask<void> StorageClientImpl::truncateChunks(std::span<TruncateChunkOp> ops,
                                                  const flat::UserInfo &userInfo,
                                                  const WriteOptions &options,
                                                  std::vector<TruncateChunkOp *> *failedOps) {
  SemaphoreGuard userCallGuard(truncateConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::truncateChunks,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  ops.size());

  auto opsPtrs = createVectorOfPtrsFromOps(ops);
  std::vector<TruncateChunkOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<TruncateChunkOp *> &ops) -> auto {
    return truncateChunksWithoutRetry(requestCtx, ops, effectiveUserInfo(userInfo), options);
  };

  auto validOps = validateChunkSize(opsPtrs);

  if (validOps.empty()) {
    XLOGF(ERR, "Empty list of ops: all the {} truncate ops are invalid", opsPtrs.size());
    goto exit;
  }

  co_await sendOpsWithRetry<TruncateChunkOp>(requestCtx, validOps, sendOps, config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(opsPtrs, *failedOps, requestCtx);
  reportNumFailedOps(*failedOps, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::truncateChunksWithoutRetry(ClientRequestContext &requestCtx,
                                                              const std::vector<TruncateChunkOp *> &ops,
                                                              const flat::UserInfo &userInfo,
                                                              const WriteOptions &options) {
  // collect target/chain infos

  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, ops);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));

  // select head target for each operation and group by node id

  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedOps,
                                     config_.traffic_control().truncate().max_batch_size(),
                                     SIZE_MAX,
                                     config_.traffic_control().truncate().random_shuffle_requests(),
                                     config_.traffic_control().truncate().batch_packing_mode());

  // create batch request and communicate with storage service
  const bool reallocateChannel = config_.traffic_control().reallocate_channel();

  auto sendReq = [&, this](size_t batchIndex,
                           const NodeId &nodeId,
                           const std::vector<TruncateChunkOp *> &batchOps) -> CoTask<bool> {
    SemaphoreGuard perServerReq(truncateConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();

    SemaphoreGuard concurrentReq(truncateConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batchOps)) {
      setErrorCodeOfOps(batchOps, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    if (!allocateChannelsForOps(chanAllocator_, batchOps, reallocateChannel)) {
      XLOGF(WARN, "Cannot allocate channel ids for {} ops, first op {}", batchOps.size(), fmt::ptr(batchOps.front()));
      setErrorCodeOfOps(batchOps, Status(StorageClientCode::kResourceBusy));
      co_return false;
    }

    auto batchReq = buildBatchRequest<TruncateChunkOp, TruncateChunksReq>(requestCtx,
                                                                          clientId_,
                                                                          nextRequestId_,
                                                                          config_,
                                                                          options,
                                                                          userInfo,
                                                                          batchOps);

    auto response = co_await sendBatchRequest<TruncateChunkOp,
                                              TruncateChunksReq,
                                              TruncateChunksRsp,
                                              &StorageMessenger::truncateChunks>(getStorageMessengerForUpdates(),
                                                                                 requestCtx,
                                                                                 routingInfo,
                                                                                 nodeId,
                                                                                 batchReq,
                                                                                 batchOps);

    if (reallocateChannel) releaseChannelsForOps(chanAllocator_, batchOps);
    co_return bool(response);
  };

  co_await processBatches<TruncateChunkOp>(requestCtx, batches, sendReq, config_.traffic_control().truncate());

  co_return Void{};
}

CoTryTask<void> StorageClientImpl::listChunks(std::span<ListChunksOp> ops,
                                              const flat::UserInfo &userInfo,
                                              const ReadOptions &options,
                                              std::vector<ListChunksOp *> *failedOps) {
  SemaphoreGuard userCallGuard(queryConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::listChunks,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  ops.size());

  auto opsPtrs = createVectorOfPtrsFromOps(ops);

  std::vector<ListChunksOp *> failedIOVec;
  if (failedOps == nullptr) failedOps = &failedIOVec;

  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<ListChunksOp *> &ops) -> auto {
    return listChunksWithoutRetry(requestCtx, ops, effectiveUserInfo(userInfo), options);
  };

  auto validOps = validateChunkIdRange(opsPtrs);

  if (validOps.empty()) {
    XLOGF(ERR, "Empty list of ops: all the {} query ops are invalid", opsPtrs.size());
    goto exit;
  }

  co_await sendOpsWithRetry<ListChunksOp>(requestCtx, validOps, sendOps, config_.retry().mergeWith(options.retry()));

  for (auto op : opsPtrs) {
    if (op->timestampRange.has_value() && op->result.statusCode && op->result.moreChunksInRange) {
      auto &last = op->result.chunkMetaVec.back();
      op->nextTimestampRange = TimestampRange{
          last.timestamp,
          op->timestampRange->end,
          last.chunkId,
      };
    }
  }

exit:
  collectFailedOps(opsPtrs, *failedOps, requestCtx);
  reportNumFailedOps(*failedOps, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::listChunksWithoutRetry(ClientRequestContext &requestCtx,
                                                          const std::vector<ListChunksOp *> &ops,
                                                          const flat::UserInfo &userInfo,
                                                          const ReadOptions &options) {
  // collect target/chain infos

  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, ops);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));

  // select head target for each operation and group by node id

  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedOps,
                                     config_.traffic_control().query().max_batch_size(),
                                     SIZE_MAX,
                                     config_.traffic_control().query().random_shuffle_requests(),
                                     config_.traffic_control().query().batch_packing_mode());

  // create batch request and communicate with storage service

  auto sendReq =
      [&, this](size_t batchIndex, const NodeId &nodeId, const std::vector<ListChunksOp *> &batchOps) -> CoTask<bool> {
    SemaphoreGuard perServerReq(queryConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();

    SemaphoreGuard concurrentReq(queryConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batchOps)) {
      setErrorCodeOfOps(batchOps, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    auto batchReq = buildBatchRequest<ListChunksOp, ListChunksReq>(requestCtx,
                                                                   clientId_,
                                                                   nextRequestId_,
                                                                   config_,
                                                                   options,
                                                                   userInfo,
                                                                   batchOps);

    auto response =
        co_await sendBatchRequest<ListChunksOp, ListChunksReq, ListChunksRsp, &StorageMessenger::listChunks>(
            messenger_,
            requestCtx,
            routingInfo,
            nodeId,
            batchReq,
            batchOps);

    co_return bool(response);
  };

  co_await processBatches<ListChunksOp>(requestCtx, batches, sendReq, config_.traffic_control().query());

  co_return Void{};
}

CoTryTask<MergeQueryChunksRsp> StorageClientImpl::mergeQueryChunks(std::span<const ChainId> chainIds,
                                                                   const ChunkIdRange &range,
                                                                   const flat::UserInfo &userInfo,
                                                                   const ReadOptions &options) {
  CO_RETURN_ON_ERROR(StatusCodeConversion::convertToStorageClientCode(validateMergeQueryChunkRange(range)));
  std::unordered_map<ChainId, size_t> sourceIndices;
  std::vector<ListChunksOp> ops;
  ops.reserve(chainIds.size());
  for (auto chainId : chainIds) {
    if (!sourceIndices.emplace(chainId, ops.size()).second) {
      co_return makeError(StorageClientCode::kInvalidArg, "merged range queries require distinct chain IDs");
    }
    ops.push_back(createListChunksOp(chainId, range.begin, range.end, range.maxNumChunkIdsToProcess));
  }

  SemaphoreGuard userCallGuard(queryConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::mergeQueryChunks,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  ops.size());
  auto opPtrs = createVectorOfPtrsFromOps(std::span(ops));
  auto sendOps = [&](const std::vector<ListChunksOp *> &pending) -> CoTryTask<void> {
    TargetSelectionSnapshot selection(options.targetSelection(), TargetSelectionMode::HeadTarget);
    auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
    auto targeted = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), selection, pending);
    auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));
    auto batches = buildBatchesFromOps(requestCtx,
                                       targeted,
                                       config_.traffic_control().query().max_batch_size(),
                                       SIZE_MAX,
                                       config_.traffic_control().query().random_shuffle_requests(),
                                       config_.traffic_control().query().batch_packing_mode());
    // The engine breaks equal-ID ties in source order, so restore that order
    // after batching, which may shuffle operations to balance requests.
    for (auto &batch : batches) {
      std::sort(batch.begin(), batch.end(), [&](const auto *left, const auto *right) {
        return sourceIndices.at(left->chainId()) < sourceIndices.at(right->chainId());
      });
    }

    auto send = [&](size_t, const NodeId &nodeId, const std::vector<ListChunksOp *> &batch) -> CoTask<bool> {
      SemaphoreGuard perServer(queryConcurrencyLimit_.getPerServerSemaphore(nodeId));
      co_await perServer.coWait();
      SemaphoreGuard concurrent(queryConcurrencyLimit_.getConcurrencySemaphore());
      co_await concurrent.coWait();
      if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batch)) {
        setErrorCodeOfOps(batch, Status(StorageClientCode::kRoutingVersionMismatch));
        co_return false;
      }
      auto nodeInfo = getNodeInfo(routingInfo, nodeId);
      if (!nodeInfo) {
        setErrorCodeOfOps(batch, nodeInfo.error());
        co_return false;
      }

      MergeQueryChunksReq request;
      request.chunkIdRange = range;
      request.tag = {clientId_, RequestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed))};
      request.retryCount = requestCtx.retryCount;
      request.userInfo = requestCtx.userInfo;
      request.featureFlags = buildFeatureFlagsFromOptions(options.debug());
      request.debugFlags = requestCtx.debugFlags;
      std::unordered_map<ChainId, size_t> batchSources;
      for (auto *op : batch) {
        op->requestId = request.tag.requestId;
        request.vChainIds.push_back(op->routingTarget.getVersionedChainId());
        batchSources.emplace(op->chainId(), batchSources.size());
      }
      ops_per_request.addSample(batch.size(), requestCtx.requestTagSet);
      auto startTime = SteadyClock::now();
      auto response =
          co_await callMessengerMethod<MergeQueryChunksReq, MergeQueryChunksRsp, &StorageMessenger::mergeQueryChunks>(
              messenger_,
              requestCtx,
              *nodeInfo,
              request);
      if (!response) {
        setErrorCodeOfOps(batch, response.error());
        co_return false;
      }

      // A malformed reply must never silently turn into an incomplete merged result.
      bool valid = response->chunks.size() <= range.maxNumChunkIdsToProcess;
      const MergeQueryChunk *previous = nullptr;
      for (const auto &entry : response->chunks) {
        if (!batchSources.contains(entry.chainId) || entry.chunkMeta.chunkId < range.begin ||
            entry.chunkMeta.chunkId >= range.end) {
          valid = false;
          break;
        }
        if (previous && (previous->chunkMeta.chunkId > entry.chunkMeta.chunkId ||
                         (previous->chunkMeta.chunkId == entry.chunkMeta.chunkId &&
                          sourceIndices.at(previous->chainId) >= sourceIndices.at(entry.chainId)))) {
          valid = false;
          break;
        }
        previous = &entry;
      }
      if (!valid) {
        setErrorCodeOfOps(batch, Status(StorageClientCode::kProtocolMismatch, "invalid merged range query response"));
        co_return false;
      }
      std::vector<ListChunksResult> results(batch.size(), ListChunksResult{Void{}, {}, false});
      for (auto &entry : response->chunks) {
        results[batchSources.at(entry.chainId)].chunkMetaVec.push_back(std::move(entry.chunkMeta));
      }
      completeBatchRequest(requestCtx, batch, results, chanAllocator_, startTime);
      co_return true;
    };
    co_await processBatches<ListChunksOp>(requestCtx, batches, send, config_.traffic_control().query());
    co_return Void{};
  };

  co_await sendOpsWithRetry<ListChunksOp>(requestCtx, opPtrs, sendOps, config_.retry().mergeWith(options.retry()));
  std::vector<ListChunksOp *> failed;
  collectFailedOps(opPtrs, failed, requestCtx);
  reportNumFailedOps(failed, requestCtx);
  if (!failed.empty()) co_return makeError(failed.front()->status());
  co_return detail::mergeQueryResults(ops, range.maxNumChunkIdsToProcess);
}

// CopyIO
template <>
typename hf3fs::storage::BatchCopyReq buildBatchRequest(const ClientRequestContext &requestCtx,
                                                        const ClientId &clientId,
                                                        std::atomic_uint64_t & /*nextRequestId*/,
                                                        const StorageClient::Config & /*config*/,
                                                        const WriteOptions &options,
                                                        const flat::UserInfo &userInfo,
                                                        const std::vector<CopyIO *> &ops) {
  std::vector<hf3fs::storage::CopyIO> payloads;
  payloads.reserve(ops.size());
  size_t requestedBytes = 0;
  const auto &requestTagSet = requestCtx.requestTagSet;
  auto tagged_bytes_per_operation = bytes_per_operation.getRecoderWithTag(requestTagSet);

  for (auto &op : ops) {
    requestedBytes += op->length;
    tagged_bytes_per_operation->addSample(op->length);

    hf3fs::storage::MessageTag tag{clientId, op->requestId, op->routingTarget.channel};
    GlobalKey key{op->routingTarget.getVersionedChainId(), op->chunkId};
    payloads.push_back({op->chunkSize, key, op->sourceChunks, tag, requestCtx.retryCount});
  }
  bytes_per_request.addSample(requestedBytes, requestTagSet);
  ops_per_request.addSample(ops.size(), requestTagSet);

  return hf3fs::storage::BatchCopyReq{std::move(payloads),
                                      userInfo,
                                      buildFeatureFlagsFromOptions(options),
                                      requestCtx.debugFlags};
}

CoTryTask<void> StorageClientImpl::batchCopy(std::span<CopyIO> copyIOs,
                                             const flat::UserInfo &userInfo,
                                             const WriteOptions &options,
                                             std::vector<CopyIO *> *failedIOs) {
  SemaphoreGuard userCallGuard(writeConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::batchCopy,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  copyIOs.size());
  std::vector<CopyIO *> copyIOPtrs = createVectorOfPtrsFromOps(copyIOs);
  std::vector<CopyIO *> failedIOVec;
  if (failedIOs == nullptr) failedIOs = &failedIOVec;
  co_return co_await batchCopyWithRetry(requestCtx, copyIOPtrs, effectiveUserInfo(userInfo), options, *failedIOs);
}

CoTryTask<void> StorageClientImpl::batchCopyWithRetry(ClientRequestContext &requestCtx,
                                                      const std::vector<CopyIO *> &copyIOs,
                                                      const flat::UserInfo &userInfo,
                                                      const WriteOptions &options,
                                                      std::vector<CopyIO *> &failedIOs) {
  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<CopyIO *> &ops) -> auto {
    return batchCopyWithoutRetry(requestCtx, ops, userInfo, options);
  };

  std::vector<CopyIO *> validIOs;
  validIOs.reserve(copyIOs.size());

  for (size_t ioIndex = 0; ioIndex < copyIOs.size(); ioIndex++) {
    auto io = copyIOs[ioIndex];
    if (io->chunkSize == 0 || io->length > io->chunkSize || io->sourceChunks.empty() || io->length == 0) {
      XLOGF(ERR,
            "#{}/{} copy io is invalid: num source chunks {}, length {}, chunk size {}",
            ioIndex + 1,
            copyIOs.size(),
            io->sourceChunks.size(),
            io->length,
            io->chunkSize);
      io->setErrorCode(Status(StorageClientCode::kInvalidArg));
    } else {
      validIOs.push_back(io);
    }
  }

  if (validIOs.empty()) {
    XLOGF(ERR, "Empty list of IOs: all the {} copy IOs are invalid", copyIOs.size());
    goto exit;
  }

  co_await sendOpsWithRetry<CopyIO>(requestCtx, validIOs, sendOps, config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(copyIOs, failedIOs, requestCtx);
  reportNumFailedOps(failedIOs, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchCopyWithoutRetry(ClientRequestContext &requestCtx,
                                                         const std::vector<CopyIO *> &copyIOs,
                                                         const flat::UserInfo &userInfo,
                                                         const WriteOptions &options) {
  // collect target/chain infos
  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedIOs = selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, copyIOs);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));

  // select storage target for each IO and group by node id
  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedIOs,
                                     config_.traffic_control().copy().max_batch_size(),
                                     config_.traffic_control().copy().max_batch_bytes(),
                                     config_.traffic_control().copy().random_shuffle_requests(),
                                     config_.traffic_control().copy().batch_packing_mode());

  // create batch copy request and comminucate with storage service
  const bool reallocateChannel = config_.traffic_control().reallocate_channel();

  auto sendReq =
      [&, this](size_t batchIndex, const NodeId &nodeId, const std::vector<CopyIO *> &batchIOs) -> CoTask<bool> {
    SemaphoreGuard perServerReq(writeConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();

    SemaphoreGuard concurrentReq(writeConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), batchIOs)) {
      setErrorCodeOfOps(batchIOs, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    if (!allocateChannelsForOps(chanAllocator_, batchIOs, reallocateChannel)) {
      XLOGF(WARN,
            "Cannot allocate channel ids for {} write IOs, first IO {}",
            batchIOs.size(),
            fmt::ptr(batchIOs.front()));
      setErrorCodeOfOps(batchIOs, Status(StorageClientCode::kResourceBusy));
      co_return false;
    }

    auto batchReq = buildBatchRequest<CopyIO, BatchCopyReq>(requestCtx,
                                                            clientId_,
                                                            nextRequestId_,
                                                            config_,
                                                            options,
                                                            userInfo,
                                                            batchIOs);
    auto response =
        co_await sendBatchRequest<CopyIO, BatchCopyReq, BatchCopyRsp, &StorageMessenger::batchCopy>(messenger_,
                                                                                                    requestCtx,
                                                                                                    routingInfo,
                                                                                                    nodeId,
                                                                                                    batchReq,
                                                                                                    batchIOs);

    if (reallocateChannel) releaseChannelsForOps(chanAllocator_, batchIOs);
    co_return bool(response);
  };

  co_await processBatches<CopyIO>(requestCtx, batches, sendReq, config_.traffic_control().copy());

  co_return Void{};
}

CoTryTask<SpaceInfoRsp> StorageClientImpl::querySpaceInfo(NodeId nodeId) {
  ClientRequestContext requestCtx(MethodType::querySpaceInfo,
                                  flat::UserInfo(),
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo = getCurrentRoutingInfo();

  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    co_return makeError(StorageClientCode::kRoutingError);
  }

  SpaceInfoReq req;
  co_return co_await callMessengerMethod<SpaceInfoReq, SpaceInfoRsp, &StorageMessenger::querySpaceInfo>(messenger_,
                                                                                                        requestCtx,
                                                                                                        *nodeInfo,
                                                                                                        req);
}

CoTryTask<CreateTargetRsp> StorageClientImpl::createTarget(NodeId nodeId, const CreateTargetReq &req) {
  ClientRequestContext requestCtx(MethodType::createTarget,
                                  req.userInfo,
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo = getCurrentRoutingInfo();

  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    co_return makeError(StorageClientCode::kRoutingError);
  }

  co_return co_await callMessengerMethod<CreateTargetReq, CreateTargetRsp, &StorageMessenger::createTarget>(messenger_,
                                                                                                            requestCtx,
                                                                                                            *nodeInfo,
                                                                                                            req);
}

CoTryTask<OfflineTargetRsp> StorageClientImpl::offlineTarget(NodeId nodeId, const OfflineTargetReq &req) {
  ClientRequestContext requestCtx(MethodType::offlineTarget,
                                  req.userInfo,
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo = getCurrentRoutingInfo();

  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    co_return makeError(StorageClientCode::kRoutingError);
  }

  co_return co_await callMessengerMethod<OfflineTargetReq, OfflineTargetRsp, &StorageMessenger::offlineTarget>(
      messenger_,
      requestCtx,
      *nodeInfo,
      req);
}

CoTryTask<RemoveTargetRsp> StorageClientImpl::removeTarget(NodeId nodeId, const RemoveTargetReq &req) {
  ClientRequestContext requestCtx(MethodType::removeTarget,
                                  req.userInfo,
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo = getCurrentRoutingInfo();

  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    co_return makeError(StorageClientCode::kRoutingError);
  }

  co_return co_await callMessengerMethod<RemoveTargetReq, RemoveTargetRsp, &StorageMessenger::removeTarget>(messenger_,
                                                                                                            requestCtx,
                                                                                                            *nodeInfo,
                                                                                                            req);
}

CoTryTask<QueryTargetsRsp> StorageClientImpl::queryTargets(NodeId nodeId, const QueryTargetsReq &req) {
  ClientRequestContext requestCtx(MethodType::queryTargets,
                                  flat::UserInfo(),
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo = getCurrentRoutingInfo();

  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    co_return makeError(StorageClientCode::kRoutingError);
  }

  co_return co_await callMessengerMethod<QueryTargetsReq, QueryTargetsRsp, &StorageMessenger::queryTargets>(messenger_,
                                                                                                            requestCtx,
                                                                                                            *nodeInfo,
                                                                                                            req);
}

CoTryTask<EnableTargetRsp> StorageClientImpl::enableTarget(NodeId nodeId, const EnableTargetReq &req) {
  ClientRequestContext requestCtx(MethodType::enableTarget,
                                  req.userInfo,
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo = getCurrentRoutingInfo();

  auto nodeInfo = getNodeInfo(routingInfo, hf3fs::flat::NodeId(nodeId));

  if (!nodeInfo) {
    XLOGF(ERR, "Cannot get node info to communicate with {}", nodeId);
    co_return makeError(StorageClientCode::kRoutingError);
  }

  co_return co_await callMessengerMethod<EnableTargetReq, EnableTargetRsp, &StorageMessenger::enableTarget>(messenger_,
                                                                                                            requestCtx,
                                                                                                            *nodeInfo,
                                                                                                            req);
}

CoTryTask<std::vector<Result<QueryChunkRsp>>> StorageClientImpl::queryChunk(const QueryChunkReq &req) {
  ClientRequestContext requestCtx(MethodType::queryChunk,
                                  flat::UserInfo(),
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  auto routingInfo = getCurrentRoutingInfo();
  auto chainInfoResult = getChainInfo(routingInfo, req.chainId);
  CO_RETURN_ON_ERROR(chainInfoResult);
  auto &chainInfo = *chainInfoResult;

  std::vector<Result<QueryChunkRsp>> rsp;
  for (auto &target : chainInfo.targets) {
    auto targetInfo = getTargetInfo(routingInfo, target.targetId, true);
    if (UNLIKELY(!targetInfo)) {
      rsp.push_back(makeError(targetInfo.error()));
      continue;
    }

    auto nodeInfo = getNodeInfo(routingInfo, *targetInfo->nodeId);
    if (!nodeInfo) {
      auto msg = fmt::format("target {} get node info failed", *targetInfo);
      XLOG(ERR, msg);
      rsp.push_back(makeError(StorageClientCode::kRoutingError, std::move(msg)));
      continue;
    }

    rsp.push_back(co_await callMessengerMethod<QueryChunkReq, QueryChunkRsp, &StorageMessenger::queryChunk>(messenger_,
                                                                                                            requestCtx,
                                                                                                            *nodeInfo,
                                                                                                            req));
  }
  co_return rsp;
}

CoTryTask<ChunkMetaVector> StorageClientImpl::getAllChunkMetadata(const ChainId &chainId,
                                                                  const TargetId &targetId,
                                                                  ChunkId begin,
                                                                  uint32_t batchSize,
                                                                  std::optional<ChunkId> *nextBegin) {
  if (batchSize > kMaxChunkMetadataPageSize) {
    co_return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                           "metadata batch size {} exceeds {}",
                           batchSize,
                           kMaxChunkMetadataPageSize);
  }
  ClientRequestContext requestCtx(MethodType::getAllChunkMetadata,
                                  flat::UserInfo(),
                                  nullptr,
                                  config_,
                                  1 /*numOps*/,
                                  0 /*retryCount*/,
                                  config_.retry().max_wait_time() /*requestTimeout*/);

  auto routingInfo = getCurrentRoutingInfo();
  auto chainInfo = getChainInfo(routingInfo, chainId);
  CO_RETURN_ON_ERROR(chainInfo);

  auto foundTarget = std::any_of(chainInfo->targets.begin(), chainInfo->targets.end(), [targetId](const auto &info) {
    return info.targetId == targetId;
  });

  if (!foundTarget) {
    co_return makeError(StorageClientCode::kInvalidArg,
                        fmt::format("Cannot find target {} on chain {}", targetId, chainId));
  }

  auto targetInfo = getTargetInfo(routingInfo, targetId, true);
  CO_RETURN_ON_ERROR(targetInfo);

  auto nodeInfo = getNodeInfo(routingInfo, *targetInfo->nodeId);
  CO_RETURN_ON_ERROR(nodeInfo);

  GetAllChunkMetadataReq req{.targetId = targetId, .pageSize = batchSize, .begin = std::move(begin)};
  // Older servers resolve a supplied chain before the target ID. Keep the initial lookup pinned to the replica.
  const bool continuing = batchSize && !req.begin.data().empty();
  if (continuing) req.vChainId = {chainId, chainInfo->chainVersion};
  auto response =
      co_await callMessengerMethod<GetAllChunkMetadataReq,
                                   GetAllChunkMetadataRsp,
                                   &StorageMessenger::getAllChunkMetadata>(messenger_, requestCtx, *nodeInfo, req);
  CO_RETURN_ON_ERROR(response);
  if (!response->paginated) {
    if (continuing) co_return makeError(StatusCode::kNotImplemented, "storage server cannot resume a metadata scan");
    if (response->nextBegin) co_return makeError(StatusCode::kDataCorruption, "unexpected cursor in full metadata");
  } else if (!batchSize || response->chunkMetaVec.size() > batchSize ||
             (response->nextBegin && (response->chunkMetaVec.empty() || response->nextBegin->data().empty() ||
                                      *response->nextBegin == req.begin))) {
    co_return makeError(StatusCode::kDataCorruption, "invalid metadata page size or continuation");
  }
  if (nextBegin) *nextBegin = std::move(response->nextBegin);
  co_return std::move(response->chunkMetaVec);
}

/* multi read and write */

MultiReadIO StorageClientImpl::createMultiReadIO(std::span<ReadIO> readIOs,
                                                 bool failFastIfChainUnavailable,
                                                 void *const userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return MultiReadIO(requestId, readIOs, failFastIfChainUnavailable, userCtx);
}

MultiUpdateIO StorageClientImpl::createMultiUpdateIO(std::span<UpdateOp> updateOps,
                                                     bool failFastIfChainUnavailable,
                                                     void *const userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return MultiUpdateIO(requestId, updateOps, failFastIfChainUnavailable, userCtx);
}

CoTryTask<void> StorageClientImpl::batchMultiRead(std::span<MultiReadIO> multiReads,
                                                  const flat::UserInfo &userInfo,
                                                  const ReadOptions &options,
                                                  std::vector<MultiReadIO *> *failedMultiReads) {
  SemaphoreGuard userCallGuard(readConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::batchMultiRead,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  multiReads.size());
  std::vector<MultiReadIO *> multiReadsPtrs = createVectorOfPtrsFromOps(multiReads);
  std::vector<MultiReadIO *> failedMultiReadsVec;
  if (failedMultiReads == nullptr) failedMultiReads = &failedMultiReadsVec;
  co_return co_await batchMultiReadWithRetry(requestCtx,
                                             multiReadsPtrs,
                                             effectiveUserInfo(userInfo),
                                             options,
                                             *failedMultiReads);
}

CoTryTask<void> StorageClientImpl::batchMultiReadWithRetry(ClientRequestContext &requestCtx,
                                                           const std::vector<MultiReadIO *> &multiReads,
                                                           const flat::UserInfo &userInfo,
                                                           const ReadOptions &options,
                                                           std::vector<MultiReadIO *> &failedMultiReads) {
  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<MultiReadIO *> &ops) -> auto {
    return batchMultiReadWithoutRetry(requestCtx, ops, userInfo, options);
  };

  std::vector<ReadIO *> readIOs;

  for (auto multiRead : multiReads) {
    auto ptrs = createVectorOfPtrsFromOps(multiRead->ios);
    readIOs.insert(readIOs.end(), ptrs.begin(), ptrs.end());
  }

  bool ok = validateDataRange(readIOs,
                              config_.traffic_control().read().max_batch_bytes(),
                              config_.check_overlapping_read_buffers());

  if (!ok) {
    XLOGF(ERR, "Found invalid IOs in {} read IOs of {} multi reads", readIOs.size(), multiReads.size());
    goto exit;
  }

  co_await sendOpsWithRetry<MultiReadIO>(requestCtx, multiReads, sendOps, config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(multiReads, failedMultiReads, requestCtx);
  reportNumFailedOps(failedMultiReads, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchMultiReadWithoutRetry(ClientRequestContext &requestCtx,
                                                              const std::vector<MultiReadIO *> &multiReads,
                                                              const flat::UserInfo &userInfo,
                                                              const ReadOptions &options) {
  // collect target/chain infos
  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::LoadBalance);

  auto routingStart = hf3fs::SteadyClock::now();
  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps =
      selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, multiReads);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));
  routing_latency.addSample(hf3fs::SteadyClock::now() - routingStart, requestCtx.requestTagSet);

  co_await processReadBatches(requestCtx, routingInfo, targetedOps, userInfo, options);
  for (auto multiRead : targetedOps) multiRead->updateStatus(true /*allowPartialSuccess*/);

  co_return Void{};
}

MultiListChunksOp StorageClientImpl::createMultiListChunksOp(std::span<ListChunksOp> ops, void *const userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return MultiListChunksOp(requestId, ops, userCtx);
}

CoTryTask<void> StorageClientImpl::batchMultiListChunks(std::span<MultiListChunksOp> multiListChunks,
                                                        const flat::UserInfo &userInfo,
                                                        const ReadOptions &options,
                                                        std::vector<MultiListChunksOp *> *failedMultiListChunks) {
  SemaphoreGuard userCallGuard(queryConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::batchMultiListChunks,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  multiListChunks.size());
  std::vector<MultiListChunksOp *> multiListChunksPtrs = createVectorOfPtrsFromOps(multiListChunks);
  std::vector<MultiListChunksOp *> failedVec;
  if (failedMultiListChunks == nullptr) failedMultiListChunks = &failedVec;
  co_return co_await batchMultiListChunksWithRetry(requestCtx,
                                                   multiListChunksPtrs,
                                                   effectiveUserInfo(userInfo),
                                                   options,
                                                   *failedMultiListChunks);
}

CoTryTask<void> StorageClientImpl::batchMultiListChunksWithRetry(
    ClientRequestContext &requestCtx,
    const std::vector<MultiListChunksOp *> &multiListChunks,
    const flat::UserInfo &userInfo,
    const ReadOptions &options,
    std::vector<MultiListChunksOp *> &failedMultiListChunks) {
  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<MultiListChunksOp *> &ops) -> auto {
    return batchMultiListChunksWithoutRetry(requestCtx, ops, userInfo, options);
  };

  // Validate at parent granularity: a MultiListChunksOp is sent only if all its sub-ops are valid
  // chunk id ranges. timestampRange is not supported by this API.
  std::vector<MultiListChunksOp *> validOps;
  validOps.reserve(multiListChunks.size());
  for (auto multiOp : multiListChunks) {
    bool valid = !multiOp->ops.empty();
    for (const auto &sub : multiOp->ops) {
      if (sub.timestampRange.has_value() || sub.range.begin > sub.range.end || sub.range.maxNumChunkIdsToProcess == 0 ||
          !validateChunkIdRangeEncoding(sub.range)) {
        XLOGF(ERR,
              "Invalid sub-op in MultiListChunksOp: timestampRange set {}, begin {}, end {}, maxNum {}",
              sub.timestampRange.has_value(),
              sub.range.begin,
              sub.range.end,
              sub.range.maxNumChunkIdsToProcess);
        valid = false;
        break;
      }
    }
    if (valid) {
      validOps.push_back(multiOp);
    } else {
      multiOp->setErrorCode(Status(StorageClientCode::kInvalidArg));
    }
  }

  if (validOps.empty()) {
    XLOGF(ERR, "Empty list of ops: all the {} multi list chunks ops are invalid", multiListChunks.size());
    goto exit;
  }

  co_await sendOpsWithRetry<MultiListChunksOp>(requestCtx,
                                               validOps,
                                               sendOps,
                                               config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(multiListChunks, failedMultiListChunks, requestCtx);
  reportNumFailedOps(failedMultiListChunks, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchMultiListChunksWithoutRetry(
    ClientRequestContext &requestCtx,
    const std::vector<MultiListChunksOp *> &multiListChunks,
    const flat::UserInfo &userInfo,
    const ReadOptions &options) {
  // collect target/chain infos
  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps =
      selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, multiListChunks);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));

  // group by node id; each MultiListChunksOp stays whole in one batch so all its ranges land in
  // the same RPC (and thus the same server-side snapshot).
  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedOps,
                                     config_.traffic_control().query().max_batch_size(),
                                     SIZE_MAX,
                                     config_.traffic_control().query().random_shuffle_requests(),
                                     config_.traffic_control().query().batch_packing_mode());

  auto sendReq = [&, this](size_t batchIndex,
                           const NodeId &nodeId,
                           const std::vector<MultiListChunksOp *> &multiOps) -> CoTask<bool> {
    SemaphoreGuard perServerReq(queryConcurrencyLimit_.getPerServerSemaphore(nodeId));
    co_await perServerReq.coWait();

    SemaphoreGuard concurrentReq(queryConcurrencyLimit_.getConcurrencySemaphore());
    co_await concurrentReq.coWait();

    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), multiOps)) {
      setErrorCodeOfOps(multiOps, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    // Flatten all sub-ops of this batch into a single ListChunksReq. The generic sendBatchRequest
    // sets each sub-op's result 1:1; buildBatchRequest keeps all payloads under one requestId, so
    // the server serves same-chain ranges from a single batchQueryChunks (single snapshot).
    std::vector<ListChunksOp *> listOps;
    for (auto &multiOp : multiOps) {
      auto ptrs = createVectorOfPtrsFromOps(multiOp->ops);
      listOps.insert(listOps.end(), ptrs.begin(), ptrs.end());
    }

    auto batchReq = buildBatchRequest<ListChunksOp, ListChunksReq>(requestCtx,
                                                                   clientId_,
                                                                   nextRequestId_,
                                                                   config_,
                                                                   options,
                                                                   userInfo,
                                                                   listOps);

    auto response =
        co_await sendBatchRequest<ListChunksOp, ListChunksReq, ListChunksRsp, &StorageMessenger::listChunks>(
            messenger_,
            requestCtx,
            routingInfo,
            nodeId,
            batchReq,
            listOps);

    for (auto &multiOp : multiOps) {
      multiOp->updateStatus();
    }

    co_return bool(response);
  };

  co_await processBatches<MultiListChunksOp>(requestCtx, batches, sendReq, config_.traffic_control().query());

  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchMultiUpdate(std::span<MultiUpdateIO> multiUpdates,
                                                    const flat::UserInfo &userInfo,
                                                    const WriteOptions &options,
                                                    std::vector<MultiUpdateIO *> *failedMultiUpdates) {
  SemaphoreGuard userCallGuard(writeConcurrencyLimit_.getUserCallSemaphore());
  co_await userCallGuard.coWait();
  ClientRequestContext requestCtx(MethodType::batchMultiUpdate,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  multiUpdates.size());
  std::vector<MultiUpdateIO *> multiUpdateIOPtrs = createVectorOfPtrsFromOps(multiUpdates);
  std::vector<MultiUpdateIO *> failedMultiUpdateVec;
  if (failedMultiUpdates == nullptr) failedMultiUpdates = &failedMultiUpdateVec;
  co_return co_await batchMultiUpdateWithRetry(requestCtx,
                                               multiUpdateIOPtrs,
                                               effectiveUserInfo(userInfo),
                                               options,
                                               *failedMultiUpdates);
}

CoTryTask<void> StorageClientImpl::batchMultiUpdateWithRetry(ClientRequestContext &requestCtx,
                                                             const std::vector<MultiUpdateIO *> &multiUpdates,
                                                             const flat::UserInfo &userInfo,
                                                             const WriteOptions &options,
                                                             std::vector<MultiUpdateIO *> &failedMultiUpdates) {
  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<MultiUpdateIO *> &ops) -> auto {
    return batchMultiUpdateWithoutRetry(requestCtx, ops, userInfo, options);
  };

  std::vector<UpdateOp *> updateOps;
  std::vector<MultiUpdateIO *> validMultiUpdates;

  for (auto multiUpdate : multiUpdates) {
    if (!multiUpdate->affinity().allowed) {
      multiUpdate->setErrorCode(Status(StorageClientCode::kInvalidArg, "no common HCA for multiUpdate"));
      continue;
    }
    std::unordered_set<ChunkId> uniqueChunks;

    for (const auto &io : multiUpdate->ios) {
      if (uniqueChunks.contains(io.chunkId)) break;
      uniqueChunks.insert(io.chunkId);
    }

    if (uniqueChunks.size() < multiUpdate->ios.size()) {
      multiUpdate->setErrorCode(
          Status(StorageClientCode::kInvalidArg, fmt::format("Found duplicate chunks in multi update")));
      continue;
    }

    auto ptrs = createVectorOfPtrsFromOps(multiUpdate->ios);
    updateOps.insert(updateOps.end(), ptrs.begin(), ptrs.end());
    validMultiUpdates.push_back(multiUpdate);
  }

  bool ok = validateDataRange(updateOps,
                              config_.traffic_control().write().max_batch_bytes(),
                              config_.check_overlapping_write_buffers());

  if (!ok) {
    XLOGF(ERR, "Found invalid ops in {} update ops of {} multi updates", updateOps.size(), multiUpdates.size());
    for (auto multiUpdate : validMultiUpdates) {
      multiUpdate->updateStatus(false /*allowPartialSuccess*/);
    }
    goto exit;
  }

  co_await sendOpsWithRetry<MultiUpdateIO>(requestCtx,
                                           validMultiUpdates,
                                           sendOps,
                                           config_.retry().mergeWith(options.retry()));

exit:
  collectFailedOps(multiUpdates, failedMultiUpdates, requestCtx);
  reportNumFailedOps(failedMultiUpdates, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientImpl::batchMultiUpdateWithoutRetry(ClientRequestContext &requestCtx,
                                                                const std::vector<MultiUpdateIO *> &multiUpdates,
                                                                const flat::UserInfo &userInfo,
                                                                const WriteOptions &options) {
  // collect target/chain infos
  TargetSelectionSnapshot targetSelectionOptions(options.targetSelection(), TargetSelectionMode::HeadTarget);

  auto routingStart = hf3fs::SteadyClock::now();
  auto completeRoutingInfo = currentRoutingInfo_.load(std::memory_order_acquire);
  auto targetedOps =
      selectRoutingTargetForOps(requestCtx, completeRoutingInfo.get(), targetSelectionOptions, multiUpdates);
  auto routingInfo = convertRoutingInfo(std::move(completeRoutingInfo));
  routing_latency.addSample(hf3fs::SteadyClock::now() - routingStart, requestCtx.requestTagSet);

  // select storage target for each IO and group by node id

  const bool reallocateChannel = config_.traffic_control().reallocate_channel();
  auto batchingStart = hf3fs::SteadyClock::now();
  auto batches = buildBatchesFromOps(requestCtx,
                                     targetedOps,
                                     reallocateChannel ? config_.traffic_control().write().max_batch_size() : 1U,
                                     config_.traffic_control().write().max_batch_bytes(),
                                     config_.traffic_control().write().random_shuffle_requests(),
                                     config_.traffic_control().write().batch_packing_mode(),
                                     true /*groupByChain*/,
                                     true /*uniqueChunkIdsPerBatch*/);
  batching_latency.addSample(hf3fs::SteadyClock::now() - batchingStart, requestCtx.requestTagSet);

  // create batch update request and communicate with storage service

  auto batchesReadyTime = hf3fs::SteadyClock::now();
  auto sendReq = [&, this](size_t batchIndex,
                           const NodeId &nodeId,
                           const std::vector<MultiUpdateIO *> &multiUpdates) -> CoTask<bool> {
    batch_queue_latency.addSample(hf3fs::SteadyClock::now() - batchesReadyTime, requestCtx.requestTagSet);
    SemaphoreGuard perServerReq(writeConcurrencyLimit_.getPerServerSemaphore(nodeId));
    SemaphoreGuard concurrentReq(writeConcurrencyLimit_.getConcurrencySemaphore());

    // collect all the update IOs from this batch of multi update ops
    std::vector<UpdateOp *> updateOps;
    for (auto &multiUpdate : multiUpdates) {
      auto ptrs = createVectorOfPtrsFromOps(multiUpdate->ios);
      updateOps.insert(updateOps.end(), ptrs.begin(), ptrs.end());
    }

    // Select transmission before admission and preserve it through request construction, even if
    // max_inline_write_bytes changes while waiting. Inline-only batches retain their admission bypass.
    selectWriteBatchTransmission<UpdateOp>(requestCtx, updateOps);

    if (!isInlineXmitOnly(updateOps)) {
      auto semWaitStart = hf3fs::SteadyClock::now();
      co_await perServerReq.coWait();
      auto perServerSemWaitEnd = hf3fs::SteadyClock::now();
      co_await concurrentReq.coWait();
      auto semWaitEnd = hf3fs::SteadyClock::now();
      semaphore_latency_per_server.addSample(perServerSemWaitEnd - semWaitStart, requestCtx.requestTagSet);
      semaphore_latency.addSample(semWaitEnd - semWaitStart, requestCtx.requestTagSet);
    }

    // compute checksums before building the batch request
    if (options.verifyChecksum()) {
      const auto type = config_.chunk_checksum_type();
      bool compute = false;
      for (auto op : updateOps) {
        if (op->cuda() && (type != ChecksumType::CRC32C || op->checksum.type != type)) {
          setErrorCodeOfOps(multiUpdates,
                            Status(StorageClientCode::kInvalidArg, "CUDA update requires a precomputed CRC32C"));
          co_return false;
        }
        compute |= op->updateType == UpdateType::WRITE && op->checksum.type != type;
      }
      if (compute) {
        co_await maybeOffloadToBgPool(requestCtx.clientConfig.offload_checksum_computation(), [&]() {
          for (auto op : updateOps) {
            if (op->updateType == UpdateType::WRITE && op->checksum.type != type) {
              XLOGF_IF(FATAL, op->checksum.type != ChecksumType::NONE, "BUG");
              op->computeChecksum(type, requestCtx.debugFlags.injectClientError());
            }
          }
        });
      }
    }

    // Routing may have changed while waiting for admission or checksum computation.
    // Do not allocate channels for a stale batch.
    if (!isLatestRoutingInfo(getCurrentRoutingInfo(), multiUpdates)) {
      setErrorCodeOfOps(multiUpdates, Status(StorageClientCode::kRoutingVersionMismatch));
      co_return false;
    }

    // Reserve new channels after RDMA admission. Existing retry channels retain their tags.
    const auto firstMultiUpdate = multiUpdates.front();
    bool channelAllocated;
    {
      auto chanBatch = chanAllocator_.batch();
      firstMultiUpdate->allocateChannel(chanBatch, reallocateChannel);
      channelAllocated = chanBatch.commit();
      // on exhaustion also free ids held by reallocated ios so other threads can use them
      if (!channelAllocated) firstMultiUpdate->releaseChannel(chanBatch);
    }
    if (!channelAllocated) {
      XLOGF(WARN,
            "Cannot allocate channel ids for {} multi updates, first IO {}",
            multiUpdates.size(),
            fmt::ptr(firstMultiUpdate));
      setErrorCodeOfOps(multiUpdates, Status(StorageClientCode::kResourceBusy));
      co_return false;
    }

    auto writeReq = buildBatchRequest<UpdateOp, WriteReq>(requestCtx,
                                                          clientId_,
                                                          nextRequestId_,
                                                          config_,
                                                          options,
                                                          userInfo,
                                                          updateOps);

    auto response = co_await sendBatchRequest<UpdateOp, WriteReq, WriteRsp, &StorageMessenger::write>(
        getStorageMessengerForUpdates(),
        requestCtx,
        routingInfo,
        nodeId,
        writeReq,
        updateOps);

    for (auto &multiUpdate : multiUpdates) {
      multiUpdate->updateStatus(false /*allowPartialSuccess*/);
    }

    if (reallocateChannel) {
      auto chanBatch = chanAllocator_.batch();
      firstMultiUpdate->releaseChannel(chanBatch);
    }
    co_return bool(response);
  };

  co_await processBatches<MultiUpdateIO>(requestCtx, batches, sendReq, config_.traffic_control().write());

  co_return Void{};
}

}  // namespace hf3fs::storage::client
