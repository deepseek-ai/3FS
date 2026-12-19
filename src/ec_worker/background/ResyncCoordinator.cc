#include "ResyncCoordinator.h"

#include <folly/Random.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Result.h>
#include <folly/experimental/coro/Sleep.h>
#include <limits>
#include <map>
#include <memory>
#include <type_traits>

#include "client/storage/blob/Blob.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Result.h"
#include "common/utils/TypeTraits.h"
#include "ec_worker/service/EcWorkerOperatorImpl.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::ec_worker::server {
namespace {
monitor::ValueRecorder ecResyncRemainingChainsCount{"ec_worker.resync.remaining_chains_count", std::nullopt, false};
monitor::ValueRecorder ecResyncRemainingChunksCount{"ec_worker.resync.remaining_chunks_count", std::nullopt, false};
monitor::ValueRecorder ecResyncChainStatus{"ec_worker.resync.chain_status", std::nullopt, false};
monitor::ValueRecorder ecResyncChainOfflineTime{"ec_worker.resync.chain_offline_time", std::nullopt, false};
monitor::LatencyRecorder ecResyncReconstructThrottleWait{"ec_worker.resync.reconstruct_throttle_wait"};
monitor::CountRecorder ecResyncReconstructThrottledBytes{"ec_worker.resync.reconstruct_throttled_bytes"};

inline flat::ChainId randomBackupChainId(const std::pair<uint32_t, uint32_t> &range) {
  return flat::ChainId{folly::Random::rand32(range.first, range.second)};
}
inline flat::TargetId randomBackupTargetId(const std::pair<uint64_t, uint64_t> &range) {
  return flat::TargetId{folly::Random::rand64(range.first, range.second)};
}

template <class T>
inline T faultInjection(ResyncCoordinator::CheckPoint checkPoint, T result) {
  (void)checkPoint;
#ifndef NDEBUG
  if (ResyncCoordinator::faultInjectionEnabled()[(size_t)checkPoint].load(std::memory_order_acquire)) {
    ResyncCoordinator::faultInjectionCount()[(size_t)checkPoint].fetch_add(1, std::memory_order_acq_rel);
    XLOGF(ERR, "fault injection on {}", magic_enum::enum_name(checkPoint));
    if constexpr (is_specialization_of_v<T, std::optional>) {
      return std::nullopt;
    } else if constexpr (std::is_pointer_v<T>) {
      return nullptr;
    } else {
      return makeError(RPCCode::kTimeout, fmt::format("fault injection: {}", magic_enum::enum_name(checkPoint)));
    }
  }
#endif
  return result;
}

std::vector<flat::ChainId> getCrChainIds(std::shared_ptr<client::RoutingInfo> ri,
                                         flat::ChainId cid,
                                         flat::CrEcMappingId mid) {
  auto routingInfo = ri->raw();

  uint32_t ecChainIdx = 0;
  auto mappingInfoRes = routingInfo->getCrEcMapping(mid);
  XLOGF_IF(FATAL, !mappingInfoRes, "Unavailable mapping id {} in getCrChainIds", mid);
  auto mappingInfo = *mappingInfoRes;

  auto chainTable = routingInfo->getChainTable(mappingInfo.ecChainTableId, mappingInfo.ecChainTableVersion);
  for (uint32_t chainIdx = 0; chainIdx < chainTable->chains.size(); chainIdx++) {
    auto chainId = chainTable->chains[chainIdx];
    if (chainId == cid) {
      ecChainIdx = chainIdx;
      break;
    }
  }

  std::vector<flat::ChainId> res;
  uint32_t crChainOffset = ecChainIdx / mappingInfo.getEcGroupSize() * mappingInfo.crGroupSize;
  auto crChainTable = routingInfo->getChainTable(mappingInfo.crChainTableId, mappingInfo.crChainTableVersion);
  for (uint32_t k = crChainOffset; k < crChainOffset + mappingInfo.crGroupSize; k++) {
    res.push_back(crChainTable->chains[k]);
  }
  return res;
}

bool checkNodeServing(EcWorkerOperatorImpl *impl,
                      std::shared_ptr<client::RoutingInfo> ri,
                      flat::CrEcMappingId mid,
                      flat::NodeId nid) {
  auto routingInfo = ri->raw();
  auto mappingInfoRes = routingInfo->getCrEcMapping(mid);
  XLOGF_IF(FATAL, !mappingInfoRes, "Unavailable mapping id {} in checkNodeServing", mid);
  auto mappingInfo = *mappingInfoRes;
  auto chainTable = routingInfo->getChainTable(mappingInfo.ecChainTableId, mappingInfo.ecChainTableVersion);
  int serving = 0, total = 0;
  for (auto chainId : chainTable->chains) {
    auto chainInfo = routingInfo->getChain(chainId);
    for (auto target : chainInfo->targets) {
      auto targetInfo = ri->getTarget(target.targetId);
      if (impl->isEcTargetId(target.targetId) && targetInfo->nodeId == nid) {
        total++;
        if (target.publicState == flat::PublicTargetState::SERVING) {
          serving++;
        }
      }
    }
  }
  return total * 3 < serving * 4;
}
}  // namespace

ResyncCoordinator::ResyncCoordinator(EcWorkerOperatorImpl *impl,
                                     flat::ChainId chainId,
                                     flat::CrEcMappingId mappingId,
                                     flat::NodeId storageNodeId)
    : impl_(impl),
      chainId_(chainId),
      mappingId_(mappingId),
      storageNodeId_(storageNodeId),
      utils_({.retryStrategy = impl_->createRetryStrategy()}, impl_->getKvEngine()),
      mgmtdClient_(impl_->getMgmtdClient()),
      storageClient_(
          std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(impl_->getStorageClient())) {}

bool ResyncCoordinator::ownsChain() const {
  auto ri = mgmtdClient_->getRoutingInfo();
  if (!ri->getCrEcMapping(mappingId_)) return false;
  auto chain = ri->getChain(chainId_);
  if (!chain) return false;
  for (const auto &target : chain->targets) {
    if (impl_->isEcTargetId(target.targetId)) {
      auto info = ri->getTarget(target.targetId);
      return info && info->nodeId == storageNodeId_;
    }
  }
  return false;
}

CoTryTask<ResyncAction> ResyncCoordinator::handle() {
  if (!ownsChain()) co_return ResyncAction::TERMINATE;
  EcWorkerChainData data;
  CO_RETURN_ON_ERROR(impl_->withConstData(chainId_, [&](const EcWorkerChainData &d) -> Result<Void> {
    data = d;
    return Void{};
  }));

  monitor::TagSet tag{{monitor::TagKey::kTag, std::to_string(chainId_)}};
  ecResyncChainStatus.getRecoderWithTag(tag)->set(static_cast<int64_t>(data.state) + 1);

  bool needRefresh = (data.state == ChainResyncState::NEED_RESYNC) || (data.state == ChainResyncState::RECONSTRUCTED);
  auto ctxResult = co_await prepareContext(needRefresh);
  CO_RETURN_AND_LOG_ON_ERROR(ctxResult);
  auto ctx = std::move(ctxResult.value());
  if (ctx.targetInfo.nodeId != storageNodeId_) co_return ResyncAction::TERMINATE;

  if (!ctx.routingInfo->getCrEcMapping(mappingId_)) {
    co_return ResyncAction::TERMINATE;
  }

  if (data.state == ChainResyncState::NORMAL) {
    co_return co_await checkEcChainState(data, ctx);
  } else if (data.state == ChainResyncState::NEED_RESYNC) {
    co_return co_await createRecoveryTarget(data, ctx);
  } else if (data.state == ChainResyncState::TARGET_CREATED) {
    co_return co_await reconstructRecoveryTarget(data, ctx);
  } else if (data.state == ChainResyncState::RECONSTRUCTED) {
    co_return co_await enableRecoveryTarget(data, ctx);
  } else {
    co_return makeError(StatusCode::kInvalidArg, "Unknown chain resync state");
  }

  co_return ResyncAction::NEED_SLEEP;
}

CoTryTask<ResyncCoordinator::ResyncContext> ResyncCoordinator::prepareContext(bool refresh) {
  ResyncContext ctx{};

  if (refresh) {
    auto refreshRes = co_await mgmtdClient_->refreshRoutingInfo(false, "ec_resync_prepare");
    CO_RETURN_AND_LOG_ON_ERROR(refreshRes);
  }
  ctx.routingInfo = mgmtdClient_->getRoutingInfo();

  auto ecChainRes = faultInjection(CheckPoint::GetChainInfo, ctx.routingInfo->getChain(chainId_));
  if (!ecChainRes) {
    auto msg = fmt::format("chain {} not in ec chain tables", chainId_);
    XLOGF(CRITICAL, msg);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, std::move(msg));
  }
  ctx.ecChainInfo = std::move(ecChainRes.value());

  auto ecTargetId = flat::TargetId{0};
  size_t ecTargetCount = 0;
  for (auto &target : ctx.ecChainInfo.targets) {
    if (impl_->isEcTargetId(target.targetId)) {
      ecTargetId = target.targetId;
      ecTargetCount++;
    }
  }
  if (ecTargetCount != 1) {
    auto msg = fmt::format("chain {} has {} ec targets, expect exactly 1, check ec_resync target id range config",
                           chainId_,
                           ecTargetCount);
    XLOGF(CRITICAL, msg);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, std::move(msg));
  }
  auto targetInfo = faultInjection(CheckPoint::GetTargetInfo, ctx.routingInfo->getTarget(ecTargetId));
  if (!targetInfo || !targetInfo->nodeId) {
    auto msg = fmt::format("Cannot find target {} in routing info", chainId_);
    XLOGF(CRITICAL, msg);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, std::move(msg));
  }
  ctx.ecTargetId = ecTargetId;
  ctx.targetInfo = *targetInfo;

  auto nodeInfo = faultInjection(CheckPoint::GetNodeInfo, ctx.routingInfo->getNode(targetInfo->nodeId.value()));
  if (!nodeInfo) {
    auto msg = fmt::format("Cannot find node {} in routing info", targetInfo->nodeId.value());
    XLOGF(CRITICAL, msg);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, std::move(msg));
  }
  ctx.nodeInfo = *nodeInfo;
  co_return ctx;
}

CoTryTask<Void> ResyncCoordinator::persistData(const EcWorkerChainData &data) {
  ResyncChainStatus status;
  status.state = data.state;
  status.reconstructRemainChains = data.reconstructRemainChains;
  status.backupTargetId = data.backupTargetId;
  status.backupChainId = data.backupChainId;
  status.backupNodeId = data.backupNodeId;
  status.backupDiskIndex = data.backupDiskIndex;
  status.lastServeTime = data.lastServeTime;
  status.ecChainVersion = data.ecChainVersion;

  auto writerGuard = co_await impl_->writerMutex_.co_scoped_lock();
  CO_RETURN_AND_LOG_ON_ERROR(
      co_await impl_->withReadWriteTxn("Resync", chainId_, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<Void> {
        return EcWorkerOperatorImpl::persistTargetData(chainId_, txn, status);
      }));
  impl_->withMutableData(chainId_, writerGuard, [&](EcWorkerChainData &mutableData) { mutableData = data; });
  // report the new state immediately, otherwise the metric lags one scan cycle behind
  monitor::TagSet tag{{monitor::TagKey::kTag, std::to_string(chainId_)}};
  ecResyncChainStatus.getRecoderWithTag(tag)->set(static_cast<int64_t>(data.state) + 1);
  co_return Void{};
}

CoTryTask<ResyncAction> ResyncCoordinator::checkEcChainState(EcWorkerChainData &data, const ResyncContext &ctx) {
  bool serving = false;
  for (auto target : ctx.ecChainInfo.targets) {
    if (target.publicState == flat::PublicTargetState::SERVING) {
      serving = true;
      break;
    }
  }

  auto nowTime = UtcTime::now();
  monitor::TagSet tag{{monitor::TagKey::kTag, std::to_string(chainId_)}};
  SCOPE_EXIT { ecResyncChainOfflineTime.getRecoderWithTag(tag)->set(Duration(nowTime - data.lastServeTime).count()); };
  robin_hood::unordered_set<std::pair<flat::NodeId, int>> brokenDisks;
  if (!serving && ctx.nodeInfo.status != flat::NodeStatus::HEARTBEAT_FAILED) {
    auto nodeServing = checkNodeServing(impl_, ctx.routingInfo, mappingId_, storageNodeId_);
    if (nodeServing) {
      bool offlineTooLong = data.lastServeTime != UtcTime{} &&
                            nowTime - data.lastServeTime > impl_->getConfig().ec_resync().resync_offline_time();
      bool manualResync = false;
      if (!offlineTooLong) {
        auto getTagRes = co_await impl_->getMgmtdClient()->getUniversalTags(flat::resyncMarkTagKey(chainId_));
        if (getTagRes.hasValue()) {
          for (auto &[k, v] : *getTagRes) {
            if (k == "ChainVer" && v == std::to_string(ctx.ecChainInfo.chainVersion)) {
              manualResync = true;
              break;
            }
          }
        }
      }
      if (!offlineTooLong && !manualResync) {
        XLOGF(CRITICAL, "ResyncCoordinator found offline chain {}", chainId_);
        co_return ResyncAction::NEED_SLEEP;
      }

      // Only chains in a non-NORMAL state have an active index key, so scanning the small
      // active prefix is semantically equivalent to scanning the whole status prefix and
      // filtering out NORMAL chains.
      auto activeChains = co_await utils_.listActiveResync();
      CO_RETURN_AND_LOG_ON_ERROR(activeChains);
      int resyncing = 1;
      if (!ctx.targetInfo.diskIndex) {
        co_return makeError(
            MgmtdClientCode::kRoutingInfoNotReady,
            fmt::format("Target {} on chain {} missing diskIndex in routing info", ctx.ecTargetId, chainId_));
      }
      brokenDisks.insert(std::make_pair(*ctx.targetInfo.nodeId, *ctx.targetInfo.diskIndex));
      for (const auto activeChainId : activeChains.value()) {
        auto chainInfoRes = ctx.routingInfo->getChain(activeChainId);
        if (chainInfoRes) {
          for (const auto &target : chainInfoRes->targets) {
            if (impl_->isEcTargetId(target.targetId)) {
              auto targetInfoRes = ctx.routingInfo->getTarget(target.targetId);
              if (targetInfoRes && targetInfoRes->nodeId && targetInfoRes->diskIndex) {
                auto diskId = std::make_pair(*targetInfoRes->nodeId, *targetInfoRes->diskIndex);
                if (!brokenDisks.contains(diskId)) {
                  resyncing++;
                  brokenDisks.insert(diskId);
                }
              }
            }
          }
        }
      }

      if (resyncing <= impl_->getConfig().ec_resync().max_resync_disks()) {
        data.state = ChainResyncState::NEED_RESYNC;
        CO_RETURN_ON_ERROR(co_await persistData(data));
        co_return ResyncAction::CONTINUE;
      } else {
        XLOGF(CRITICAL, "ResyncCoordinator found offline chain {}", chainId_);
        co_return ResyncAction::NEED_SLEEP;
      }
    }
  }
  auto lastServeTime = data.lastServeTime;
  data.lastServeTime = nowTime;
  data.ecChainVersion = ctx.ecChainInfo.chainVersion;
  if (nowTime - lastServeTime > impl_->getConfig().ec_resync().resync_health_record_time()) {
    CO_RETURN_ON_ERROR(co_await persistData(data));
  }
  co_return ResyncAction::NEED_SLEEP;
}

CoTryTask<ResyncAction> ResyncCoordinator::createRecoveryTarget(EcWorkerChainData &data, const ResyncContext &ctx) {
  XLOGF(CRITICAL, "STATE NEED_RESYNC {}", chainId_);
  for (auto &target : ctx.ecChainInfo.targets) {
    if (cancel_.isCancellationRequested()) {
      co_return ResyncAction::CONTINUE;
    }
    auto disableRsp = faultInjection(CheckPoint::DisableEcTarget,
                                     co_await mgmtdClient_->disableTarget(impl_->getUserInfo(), target.targetId));
    XLOGF(CRITICAL, "disableEcTarget {}", target.targetId);
    CO_RETURN_AND_LOG_ON_ERROR(disableRsp);
  }

  auto crChainIds = getCrChainIds(ctx.routingInfo, chainId_, mappingId_);
  constexpr int kMaxInterrupt = 1024;
  std::vector<storage::client::blob::InterruptEncodeOp> ops;
  for (auto crChainId : crChainIds) {
    auto op = storageClient_->createInterruptEncodeOp(crChainId,
                                                      storage::client::blob::blobIdRange().first,
                                                      storage::client::blob::blobIdRange().second,
                                                      kMaxInterrupt);
    ops.push_back(std::move(op));
  }
  while (!ops.empty()) {
    if (cancel_.isCancellationRequested()) {
      co_return ResyncAction::CONTINUE;
    }
    // multi-op batch transactions deadlock when cancelled mid-flight: the IO collector in
    // StorageClientTxn aborts on cancellation while the transaction coroutines still wait on
    // their batons, and collectAllRange then never finishes. shield these calls from the stop
    // token; the cancellation checks between batches keep stop responsive.
    auto interruptRsp = faultInjection(CheckPoint::InterruptEncode,
                                       co_await folly::coro::co_withCancellation(
                                           folly::CancellationToken{},
                                           storageClient_->batchInterruptEncode(ops, impl_->getStorageUserInfo())));
    if (interruptRsp.hasError()) {
      XLOGF(CRITICAL, "batchInterrupt failed {}", interruptRsp.error());
      CO_RETURN_ERROR(interruptRsp);
    }
    for (auto &op : ops) {
      if (op.failure()) {
        XLOGF(CRITICAL, "batchInterrupt failed status {}", op.status());
        co_return makeError(op.status());
      }
    }
    std::vector<storage::client::blob::InterruptEncodeOp> newOps;
    for (auto &op : ops) {
      if (op.result->nextRange) {
        auto newOp = storageClient_->createInterruptEncodeOp(op.chainId(),
                                                             op.result->nextRange->begin,
                                                             op.result->nextRange->end,
                                                             kMaxInterrupt);
        newOps.push_back(std::move(newOp));
      }
    }
    std::swap(ops, newOps);
  }

  // serialize disk selection and recovery target creation in this process, so that a concurrent
  // selection always sees the previous one as a TARGET_CREATED status in the shared kv.
  auto selectGuard = co_await impl_->resyncDiskSelectMutex_.co_scoped_lock();

  // each in-flight resync (TARGET_CREATED: recovery target created but its data not landed yet)
  // reserves space on its selected disk. the statuses are in the shared kv, so reservations made
  // by other ec_workers are also visible here.
  std::map<std::pair<flat::NodeId, uint32_t>, uint64_t> reservedSpace;
  auto reservationSize = impl_->getConfig().ec_resync().resync_disk_reservation_size();
  auto activeChains = co_await utils_.listActiveResync();
  CO_RETURN_AND_LOG_ON_ERROR(activeChains);
  for (auto activeChainId : activeChains.value()) {
    auto statusResult = co_await utils_.getResync(activeChainId);
    CO_RETURN_AND_LOG_ON_ERROR(statusResult);
    if (!statusResult->has_value() || statusResult->value().state != ChainResyncState::TARGET_CREATED) {
      continue;
    }
    const auto &status = statusResult->value();
    if (status.backupNodeId != 0) {
      reservedSpace[{status.backupNodeId, status.backupDiskIndex}] += reservationSize;
    } else {
      // status written by an old version: fall back to routing info, which may not contain
      // a backup target created after this ctx snapshot was taken.
      auto backupTarget = ctx.routingInfo->getTarget(status.backupTargetId);
      if (backupTarget && backupTarget->nodeId && backupTarget->diskIndex) {
        reservedSpace[{*backupTarget->nodeId, *backupTarget->diskIndex}] += reservationSize;
      }
    }
  }

  // pick the eligible backup disk with the most available space instead of the first fit.
  auto backupDisks = impl_->getBackupDisks();
  Result<uint32_t> selectedDiskResult =
      makeError(StorageClientCode::kNoSpace, fmt::format("all disk has low space for resync {}", chainId_));
  uint64_t selectedAvailable = 0;
  std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoCache;
  std::map<flat::NodeId, Result<storage::QueryTargetsRsp>> targetInfoCache;
  for (uint32_t curDisk = 0; curDisk < backupDisks.size(); ++curDisk) {
    auto disk = backupDisks[curDisk];
    if (disk.node_id() == ctx.targetInfo.nodeId.value()) {
      continue;
    }
    auto targets = targetInfoCache.find(disk.node_id());
    if (targets == targetInfoCache.end()) {
      targets =
          targetInfoCache.emplace(disk.node_id(), co_await storageClient_->queryTargets(disk.node_id(), {})).first;
    }
    if (targets->second.hasError() ||
        std::any_of(targets->second->targets.begin(), targets->second->targets.end(), [&](const auto &target) {
          return target.diskIndex == disk.disk_index() && target.diskError;
        })) {
      continue;
    }
    auto it = spaceInfoCache.find(disk.node_id());
    if (it == spaceInfoCache.end()) {
      it = spaceInfoCache.emplace(disk.node_id(), co_await storageClient_->querySpaceInfo(disk.node_id())).first;
    }
    auto &spaceRes = it->second;
    if (spaceRes.hasValue() && disk.disk_index() < spaceRes->spaceInfos.size()) {
      auto freeSpace = spaceRes->spaceInfos[disk.disk_index()].free;
      auto reservedIt = reservedSpace.find({disk.node_id(), disk.disk_index()});
      uint64_t reserved = reservedIt != reservedSpace.end() ? reservedIt->second : 0;
      auto available = freeSpace > reserved ? freeSpace - reserved : 0;
      if (available > ctx.targetInfo.usedSize * 2 && available > selectedAvailable) {
        selectedDiskResult = curDisk;
        selectedAvailable = available;
      }
    }
  }
  selectedDiskResult = faultInjection(CheckPoint::SelectRecoveryDisk, selectedDiskResult);
  if (selectedDiskResult.hasError()) {
    XLOGF(CRITICAL, "{}", selectedDiskResult.error());
    co_return makeError(std::move(selectedDiskResult.error()));
  }
  auto selectedDisk = *selectedDiskResult;
  XLOGF(CRITICAL,
        "selectRecoveryDisk node {} disk {} available {} for resync {}",
        backupDisks[selectedDisk].node_id(),
        backupDisks[selectedDisk].disk_index(),
        selectedAvailable,
        chainId_);

  auto backupTargetId = randomBackupTargetId(impl_->getResyncTargetIdRange());
  auto backupChainId = randomBackupChainId(impl_->getResyncChainIdRange());

  storage::CreateTargetReq req;
  req.userInfo = impl_->getStorageUserInfo();
  req.targetId = backupTargetId;
  req.allowExistingTarget = false;
  req.chainId = backupChainId;
  req.diskIndex = backupDisks[selectedDisk].disk_index();
  auto createTargetRsp =
      faultInjection(CheckPoint::CreateRecoveryTarget,
                     co_await storageClient_->createTarget(backupDisks[selectedDisk].node_id(), req));
  CO_RETURN_AND_LOG_ON_ERROR(createTargetRsp);

  flat::ChainSetting chainSetting;
  chainSetting.chainId = backupChainId;
  flat::ChainTargetSetting chainTargetSetting;
  chainTargetSetting.targetId = backupTargetId;
  chainSetting.targets = std::vector<flat::ChainTargetSetting>(1, chainTargetSetting);
  std::vector<flat::ChainSetting> chainSettings(1, chainSetting);
  auto setChainsRsp = faultInjection(CheckPoint::CreateRecoveryChain,
                                     co_await mgmtdClient_->setChains(impl_->getUserInfo(), chainSettings));
  CO_RETURN_AND_LOG_ON_ERROR(setChainsRsp);

  data.state = ChainResyncState::TARGET_CREATED;
  data.reconstructRemainChains = crChainIds;
  data.backupTargetId = backupTargetId;
  data.backupChainId = backupChainId;
  data.backupNodeId = backupDisks[selectedDisk].node_id();
  data.backupDiskIndex = backupDisks[selectedDisk].disk_index();

  CO_RETURN_ON_ERROR(co_await persistData(data));
  co_return ResyncAction::CONTINUE;
}

CoTryTask<bool> ResyncCoordinator::recoveryDiskFailed(const EcWorkerChainData &data) {
  auto nodeId = data.backupNodeId;
  if (nodeId == 0) {
    auto target = mgmtdClient_->getRoutingInfo()->getTarget(data.backupTargetId);
    if (!target || !target->nodeId) co_return false;
    nodeId = *target->nodeId;
  }
  auto targets = co_await storageClient_->queryTargets(nodeId, {});
  CO_RETURN_ON_ERROR(targets);
  for (const auto &target : targets->targets) {
    if (target.diskError && (target.targetId == data.backupTargetId ||
                             (data.backupNodeId != 0 && target.diskIndex == data.backupDiskIndex))) {
      co_return true;
    }
  }
  co_return false;
}

CoTryTask<ResyncAction> ResyncCoordinator::reconstructRecoveryTarget(EcWorkerChainData &data,
                                                                     const ResyncContext &ctx) {
  XLOGF(CRITICAL, "STATE TARGET_CREATED {}", chainId_);
  monitor::TagSet tag{{monitor::TagKey::kTag, std::to_string(chainId_)}};
  if (data.reconstructRemainChains.empty()) {
    XLOGF(INFO, "reconstructRecoveryTarget {}: reconstruct finish", chainId_.toUnderType());
    ecResyncRemainingChainsCount.getRecoderWithTag(tag)->set(0);
    ecResyncRemainingChunksCount.getRecoderWithTag(tag)->set(0);
    data.state = ChainResyncState::RECONSTRUCTED;
    CO_RETURN_ON_ERROR(co_await persistData(data));
    co_return ResyncAction::CONTINUE;
  } else {
    XLOGF(INFO, "reconstructRecoveryTarget {}: start reconstruct", chainId_.toUnderType());
    auto reconstructChainId = data.reconstructRemainChains.back();
    ecResyncRemainingChainsCount.getRecoderWithTag(tag)->set(data.reconstructRemainChains.size());
    auto blobIdRange = storage::client::blob::blobIdRange();
    auto batchSize = impl_->getConfig().ec_resync().reconstruct_batch_size();
    auto listBatchSize =
        std::max(batchSize, impl_->getConfig().ec_resync().reconstruct_list_batch_size() / batchSize * batchSize);
    auto chunkIdRange = storage::ChunkIdRange{blobIdRange.first, blobIdRange.second, listBatchSize};
    uint64_t remainChunkNum = 0;
    while (true) {
      if (cancel_.isCancellationRequested()) {
        co_return ResyncAction::CONTINUE;
      }
      XLOGF(INFO, "reconstructRecoveryTarget {}: progress listECBlobs", chainId_.toUnderType());
      auto listOp = storageClient_->createListECBlobs(reconstructChainId,
                                                      chunkIdRange.begin,
                                                      chunkIdRange.end,
                                                      chunkIdRange.maxNumChunkIdsToProcess);
      std::span<storage::client::blob::ListECBlobs> listReq(&listOp, 1);
      auto listRes = co_await storageClient_->listECBlobs(listReq, impl_->getStorageUserInfo());
      XLOGF(INFO, "reconstructRecoveryTarget {}: progress listECBlobs return", chainId_.toUnderType());
      if (listRes.hasError()) {
        XLOGF(CRITICAL,
              "ListECBlobs failed when resync(list) {}, chain {}, range {}",
              listRes.error(),
              reconstructChainId,
              chunkIdRange);
        CO_RETURN_ERROR(listRes);
      } else if (listOp.result.hasError()) {
        XLOGF(CRITICAL,
              "ListECBlobs result no value when resync(list) {}, chain {}, range {}",
              listOp.result.error(),
              reconstructChainId,
              chunkIdRange);
        CO_RETURN_ERROR(listOp.result);
      } else {
        auto result = listOp.result.value();
        remainChunkNum += result.blobs.size();
        ecResyncRemainingChunksCount.getRecoderWithTag(tag)->set(remainChunkNum);
        if (!result.nextRange) {
          break;
        }
        chunkIdRange = *result.nextRange;
      }
    }
    XLOGF(INFO, "reconstructRecoveryTarget {}: progress finished", chainId_.toUnderType());

    chunkIdRange = storage::ChunkIdRange{blobIdRange.first, blobIdRange.second, listBatchSize};
    while (true) {
      if (cancel_.isCancellationRequested()) {
        co_return ResyncAction::CONTINUE;
      }
      XLOGF(INFO, "reconstructRecoveryTarget {}: resync listECBlobs", chainId_.toUnderType());
      auto listOp = storageClient_->createListECBlobs(reconstructChainId,
                                                      chunkIdRange.begin,
                                                      chunkIdRange.end,
                                                      chunkIdRange.maxNumChunkIdsToProcess);
      std::span<storage::client::blob::ListECBlobs> listReq(&listOp, 1);
      auto listRes = faultInjection(CheckPoint::ListECBlobs,
                                    co_await storageClient_->listECBlobs(listReq, impl_->getStorageUserInfo()));
      XLOGF(INFO, "reconstructRecoveryTarget {}: resync listECBlobs return", chainId_.toUnderType());
      if (listRes.hasError()) {
        XLOGF(CRITICAL,
              "ListECBlobs failed when resync {}, chain {}, range {}",
              listRes.error(),
              reconstructChainId,
              chunkIdRange);
        CO_RETURN_ERROR(listRes);
      } else if (listOp.result.hasError()) {
        XLOGF(CRITICAL,
              "ListECBlobs result no value when resync {}, chain {}, range {}",
              listOp.result.error(),
              reconstructChainId,
              chunkIdRange);
        CO_RETURN_ERROR(listOp.result);
      } else {
        XLOGF(INFO, "reconstructRecoveryTarget {}: resync reconstruct", chainId_.toUnderType());
        auto result = listOp.result.value();
        auto rdmabuf = co_await impl_->getReconstructRdmabufPool()->allocate();
        auto readBuffer = storage::client::IOBuffer{rdmabuf};
        auto singleBufferSize = impl_->getConfig().ec_resync().reconstruct_buffer_size();
        for (size_t startIdx = 0; startIdx < result.blobs.size(); startIdx += batchSize) {
          if (cancel_.isCancellationRequested()) {
            co_return ResyncAction::CONTINUE;
          }
          size_t endIdx = std::min(startIdx + batchSize, result.blobs.size());
          auto bytesPerSec = impl_->getConfig().ec_resync().reconstruct_bytes_per_sec();
          if (bytesPerSec != 0) {
            uint64_t batchBytes = 0;
            for (auto i = startIdx; i < endIdx; i++) {
              batchBytes += result.blobs[i].blobMeta.length;
            }
            auto wait =
                impl_->getReconstructLimiter().reserve(batchBytes,
                                                       bytesPerSec,
                                                       impl_->getConfig().ec_resync().reconstruct_burst_seconds());
            if (wait > Duration::zero()) {
              ecResyncReconstructThrottleWait.addSample(wait);
              ecResyncReconstructThrottledBytes.addSample(batchBytes);
              co_await folly::coro::sleepReturnEarlyOnCancel(wait);
              if (cancel_.isCancellationRequested()) {
                co_return ResyncAction::CONTINUE;
              }
            }
          }
          std::vector<storage::client::blob::ReconstructIO> reconstructOps;
          for (auto i = startIdx; i < endIdx; i++) {
            const auto &blob = result.blobs[i];
            reconstructOps.push_back(
                storageClient_->createReconstructIO(reconstructChainId,
                                                    blob.blobId,
                                                    blob.blobMeta,
                                                    chainId_,
                                                    data.backupChainId,
                                                    readBuffer.data() + (i - startIdx) * singleBufferSize,
                                                    singleBufferSize,
                                                    &readBuffer));
            impl_->appendTraceLog(EcWorkerEventTrace{
                .nodeId = impl_->getNodeId(),
                .eventType = EventType::Reconstruct,
                .chainId = reconstructChainId,
                .blobId = blob.blobId,
            });
          }
          // shield from the stop token, see the comment on batchInterruptEncode.
          auto res = faultInjection(CheckPoint::ReconstructRecoveryTarget,
                                    co_await folly::coro::co_withCancellation(
                                        folly::CancellationToken{},
                                        storageClient_->batchReconstruct(reconstructOps, impl_->getStorageUserInfo())));
          XLOGF(INFO, "reconstructRecoveryTarget {}: resync reconstruct return", chainId_.toUnderType());

          auto newRoutingInfo = mgmtdClient_->getRoutingInfo();
          auto newTargetInfo = newRoutingInfo->getTarget(data.backupTargetId);
          bool targetNotAvailable = !newTargetInfo || newTargetInfo->publicState != flat::PublicTargetState::SERVING;
          if (res.hasError()) {
            XLOGF(ERR, "Reconstruct failed res {}", res.error());
            if (targetNotAvailable) {
              data.state = ChainResyncState::NEED_RESYNC;
              CO_RETURN_ON_ERROR(co_await persistData(data));
            }
            co_return makeError(res.error());
          } else {
            for (const auto &op : reconstructOps) {
              if (op.failure()) {
                XLOGF(ERR, "Reconstruct failed {}", op.status());
                if (targetNotAvailable) {
                  data.state = ChainResyncState::NEED_RESYNC;
                  CO_RETURN_ON_ERROR(co_await persistData(data));
                }
                co_return makeError(op.status());
              } else {
                remainChunkNum--;
              }
            }
          }
          ecResyncRemainingChunksCount.getRecoderWithTag(tag)->set(remainChunkNum);
        }

        if (!result.nextRange) {
          break;
        }
        chunkIdRange = *result.nextRange;
      }
    }
    XLOGF(INFO, "reconstructRecoveryTarget {}: chain complete", chainId_.toUnderType());
    data.reconstructRemainChains.pop_back();
    CO_RETURN_ON_ERROR(co_await persistData(data));
    co_return ResyncAction::CONTINUE;
  }
}

CoTryTask<ResyncAction> ResyncCoordinator::enableRecoveryTarget(EcWorkerChainData &data, const ResyncContext &ctx) {
  XLOGF(CRITICAL, "STATE RECONSTRUCTED {}", chainId_);
  auto ssdTargetInfo =
      faultInjection(CheckPoint::GetRecoveryTargetInfo, ctx.routingInfo->getTarget(data.backupTargetId));
  if (!ssdTargetInfo || ssdTargetInfo->targetId != data.backupTargetId || !ssdTargetInfo->nodeId) {
    data.state = ChainResyncState::NEED_RESYNC;
    XLOGF(CRITICAL, "RECONSTRUCTED ssd target {} info not found {}", data.backupTargetId, chainId_);
    CO_RETURN_ON_ERROR(co_await persistData(data));
    co_return ResyncAction::CONTINUE;
  }
  auto failed = co_await recoveryDiskFailed(data);
  CO_RETURN_ON_ERROR(failed);
  if (*failed) {
    data.state = ChainResyncState::NEED_RESYNC;
    XLOGF(CRITICAL, "RECONSTRUCTED ssd target {} disk failed {}", data.backupTargetId, chainId_);
    CO_RETURN_ON_ERROR(co_await persistData(data));
    co_return ResyncAction::CONTINUE;
  }

  auto removeRsp = faultInjection(CheckPoint::RemoveFromRecoveryChain,
                                  co_await mgmtdClient_->updateChain(impl_->getUserInfo(),
                                                                     data.backupChainId,
                                                                     data.backupTargetId,
                                                                     mgmtd::UpdateChainReq::Mode::FORCE_REMOVE));
  if (removeRsp.hasError()) {
    XLOGF(CRITICAL, "updateChain force remove failed {}", removeRsp.error());
    CO_RETURN_ERROR(removeRsp);
  }

  auto disableRsp = faultInjection(CheckPoint::OfflineRecoveryTarget,
                                   co_await mgmtdClient_->disableTarget(impl_->getUserInfo(), data.backupTargetId));
  if (disableRsp.hasError()) {
    XLOGF(CRITICAL, "RECONSTRUCTED disableTarget failed {}", disableRsp.error());
    CO_RETURN_ERROR(disableRsp);
  }

  storage::EnableTargetReq enableReq;
  enableReq.userInfo = impl_->getStorageUserInfo();
  enableReq.targetId = data.backupTargetId;
  enableReq.moveToChainId = chainId_;
  auto enableRsp = faultInjection(CheckPoint::ReenableRecoveryTarget,
                                  co_await storageClient_->enableTarget(*ssdTargetInfo->nodeId, enableReq));
  if (enableRsp.hasError()) {
    XLOGF(CRITICAL, "RECONSTRUCTED enableTarget failed {}", enableRsp.error());
    CO_RETURN_ERROR(enableRsp);
  }

  auto addRsp = faultInjection(CheckPoint::AddIntoEcChain,
                               co_await mgmtdClient_->updateChain(impl_->getUserInfo(),
                                                                  chainId_,
                                                                  data.backupTargetId,
                                                                  mgmtd::UpdateChainReq::Mode::FORCE_ADD));
  if (addRsp.hasError()) {
    XLOGF(CRITICAL, "updateChain force add failed {}", addRsp.error());
    CO_RETURN_ERROR(addRsp);
  }

  auto rotateRsp =
      faultInjection(CheckPoint::RotateLastSrv,
                     co_await mgmtdClient_->rotateLastSrv(impl_->getUserInfo(), chainId_, data.backupTargetId));
  if (rotateRsp.hasError()) {
    XLOGF(CRITICAL, "rotateLastSrv add to head failed {}", rotateRsp.error());
    CO_RETURN_ERROR(rotateRsp);
  }

  auto refreshRsp = faultInjection(CheckPoint::RefreshRoutingInfo,
                                   co_await mgmtdClient_->refreshRoutingInfo(false, "ec_resync_after_rotate"));
  if (refreshRsp.hasError()) {
    XLOGF(CRITICAL, "refreshRoutingInfo failed {}", refreshRsp.error());
    CO_RETURN_ERROR(refreshRsp);
  }

  auto newEcChainInfo = mgmtdClient_->getRoutingInfo()->getChain(chainId_);
  if (!newEcChainInfo) {
    auto res = fmt::format("New ec chain {} not found in routing info", chainId_);
    XLOGF(CRITICAL, res);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, res);
  }
  if (newEcChainInfo->chainVersion <= data.ecChainVersion) {
    auto res = fmt::format("New ec chain {} version wrong {} <= {}",
                           chainId_,
                           newEcChainInfo->chainVersion,
                           data.ecChainVersion);
    XLOGF(CRITICAL, res);
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, res);
  }

  // Clear the ResyncMark tag now that resync has completed successfully.
  {
    auto clearRes = co_await mgmtdClient_->setUniversalTags(impl_->getUserInfo(),
                                                            flat::resyncMarkTagKey(chainId_),
                                                            std::vector<flat::TagPair>{},
                                                            flat::SetTagMode::REPLACE);
    if (clearRes.hasError()) {
      XLOGF(ERR, "Failed to clear ResyncMark tag for chain {}: {}", chainId_, clearRes.error());
    }
  }

  data.state = ChainResyncState::NORMAL;
  data.lastServeTime = UtcTime::now();
  CO_RETURN_ON_ERROR(co_await persistData(data));
  co_return ResyncAction::NEED_SLEEP;
}

CoTask<void> ResyncCoordinator::start() {
  XLOGF(CRITICAL, "Resync coordinator start for chain {}", chainId_);
  // propagate the cancellation token into the whole run, so stop() interrupts every
  // cancellation-aware await inside (mgmtd polls, FDB retry backoffs, buffer waits, the
  // sleeps between steps). cancellation mid-step is equivalent to a crash, which the
  // persisted state machine already tolerates. swallow OperationCancelled here: any
  // exception escaping a DynamicCoroutinesPool task is fatal.
  auto res = co_await folly::coro::co_awaitTry(folly::coro::co_withCancellation(cancel_.getToken(), run()));
  if (UNLIKELY(res.hasException() && !res.hasException<folly::OperationCancelled>())) {
    res.throwUnlessValue();
  }
  terminated_.store(true);
}

CoTryTask<ResyncAction> runResyncStep(DynamicCoroutinesPool &pool,
                                      CancellationToken cancel,
                                      CoTryTask<ResyncAction> step) {
  folly::coro::Baton done;
  folly::Try<Result<ResyncAction>> result;
  co_await pool.coEnqueue(folly::coro::co_invoke([&]() -> CoTask<void> {
    result = co_await folly::coro::co_awaitTry(folly::coro::co_withCancellation(cancel, std::move(step)));
    done.post();
  }));
  // Once admitted, drain the step before destroying its result and completion baton.
  co_await folly::coro::co_withCancellation(folly::CancellationToken{}, done);
  co_return std::move(result).value();
}

CoTryTask<ResyncAction> ResyncCoordinator::initialize() {
  if (cancel_.isCancellationRequested()) co_return ResyncAction::TERMINATE;
  auto statusRes = co_await utils_.getResync(chainId_);
  CO_RETURN_ON_ERROR(statusRes);
  if (statusRes->has_value()) {
    auto writerGuard = co_await impl_->writerMutex_.co_scoped_lock();
    auto status = **statusRes;

    // Write the status back once to reconcile the resync-active index, so the index is
    // automatically backfilled/cleaned up after an upgrade or restart.
    auto reconcileRes =
        co_await impl_->withReadWriteTxn("ResyncActiveReconcile",
                                         chainId_,
                                         [&](kv::IReadWriteTransaction &txn) -> CoTryTask<Void> {
                                           return EcWorkerOperatorImpl::persistTargetData(chainId_, txn, status);
                                         });
    if (reconcileRes.hasError()) {
      XLOGF(CRITICAL, "Reconcile resync active index failed for chain {}: {}", chainId_, reconcileRes.error());
    }

    EcWorkerChainData data;
    data.state = status.state;
    data.reconstructRemainChains = status.reconstructRemainChains;
    data.backupChainId = status.backupChainId;
    data.backupTargetId = status.backupTargetId;
    data.backupNodeId = status.backupNodeId;
    data.backupDiskIndex = status.backupDiskIndex;
    data.lastServeTime = status.lastServeTime;
    data.ecChainVersion = status.ecChainVersion;
    impl_->withMutableData(chainId_, writerGuard, [&](EcWorkerChainData &mutableData) { mutableData = data; });
  }
  co_return ResyncAction::CONTINUE;
}

CoTask<void> ResyncCoordinator::run() {
  while (!cancel_.isCancellationRequested()) {
    auto initialized = co_await runResyncStep(impl_->resyncCoordPool_, cancel_.getToken(), initialize());
    if (initialized.hasError()) {
      XLOGF(CRITICAL, "Get resync status from FDB error: {}", initialized.error());
      co_await folly::coro::sleepReturnEarlyOnCancel(impl_->getConfig().ec_resync().resync_progress_wait_time());
    } else {
      if (*initialized == ResyncAction::TERMINATE) co_return;
      break;
    }
  }
  while (!cancel_.isCancellationRequested()) {
    auto res = co_await runResyncStep(impl_->resyncCoordPool_, cancel_.getToken(), handle());
    if (res.hasError() || res.value() == ResyncAction::NEED_SLEEP) {
      auto waitTimeMs = impl_->getConfig().ec_resync().resync_progress_wait_time().asMs().count();
      auto randWaitTime = Duration(std::chrono::milliseconds(waitTimeMs + folly::Random::rand64(waitTimeMs)));
      co_await folly::coro::sleepReturnEarlyOnCancel(randWaitTime);
    } else if (res.value() == ResyncAction::TERMINATE) {
      break;
    }
  }
}

void ResyncCoordinator::stop() { cancel_.requestCancellation(); }

bool ResyncCoordinator::terminated() { return terminated_.load(); }

}  // namespace hf3fs::ec_worker::server
