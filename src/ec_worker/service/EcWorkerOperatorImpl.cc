#include "EcWorkerOperatorImpl.h"

#include <algorithm>
#include <chrono>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/functional/Partial.h>
#include <folly/synchronization/CallOnce.h>
#include <set>

#include "EcWorkerData.h"
#include "EcWorkerServer.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/monitor/Recorder.h"
#include "common/utils/StatusCode.h"
#include "ec_worker/protocol/Constants.h"
#include "ec_worker/protocol/EventLog.h"
#include "ec_worker/utils/EcScanTracker.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::ec_worker::server {
namespace {
monitor::ValueRecorder ecEncodeChainCount{"ec_worker.encode.chain_count"};
monitor::ValueRecorder ecEncodeBlobCount{"ec_worker.encode.blob_count"};
monitor::ValueRecorder ecEncodeRemainBlobCount{"ec_worker.encode.remain_blob_count"};
monitor::ValueRecorder ecEncodeNewBlobCount{"ec_worker.encode.new_blob_count"};
monitor::ValueRecorder ecValidateRemainingChainsCount{"ec_worker.validate.remaining_chains_count", std::nullopt, false};
monitor::ValueRecorder ecValidateProcessedChunksCount{"ec_worker.validate.processed_chunks_count", std::nullopt, false};
monitor::ValueRecorder ecValidateErrorChunksCount{"ec_worker.validate.error_chunks_count", std::nullopt, false};
monitor::ValueRecorder ecValidateUnverifiedChunksCount{"ec_worker.validate.unverified_chunks_count",
                                                       std::nullopt,
                                                       false};
monitor::CountRecorder ecValidateCheckFailCount{"ec_worker.validate.check_fail_count"};
// Unix seconds of the last time validateBlob covered a CR chain completely: every page
// checked and no blob left unverified. Tagged per CR chain; a stale value flags a chain
// that keeps failing partway.
monitor::ValueRecorder ecValidateLastFullCheckTime{"ec_worker.validate.last_full_check_time", std::nullopt, false};
monitor::CountRecorder ecEncodeSmallChunkCount{"ec_worker.encode.small_chunk_count"};
monitor::CountRecorder ecEncodeSubmitFailCount{"ec_worker.encode.submit_fail_count"};
monitor::CountRecorder ecEncodeUnavailableChainCount{"ec_worker.encode.unavailable_chain_count"};
monitor::CountRecorder ecGcUnavailableChainSkipCount{"ec_worker.gc.unavailable_chain_skip_count"};
monitor::ValueRecorder ecEncodeEncodedBlobCount{"ec_worker.encode.encoded_blob_count"};
monitor::ValueRecorder ecEncodeExpectedBlobCount{"ec_worker.encode.expected_blob_count"};

inline flat::NodeId toStorageNodeId(flat::NodeId nodeId) { return flat::NodeId(nodeId - 10000); }

flat::UserInfo generateUserInfo(const UserConfig &cfg) {
  auto uid = cfg.uid() != -1 ? cfg.uid() : static_cast<int64_t>(geteuid());
  auto gid = cfg.gid() != -1 ? cfg.gid() : static_cast<int64_t>(getegid());
  std::vector<flat::Gid> groups;
  if (cfg.gids().empty()) {
    auto n = getgroups(0, nullptr);
    std::vector<gid_t> gs(n);
    if (getgroups(n, gs.data()) < 0) {
      XLOGF(ERR, "failed to get supplementary groups for uid {}, going with egid {} only", uid, gid);
    }
    for (auto g : gs) groups.emplace_back(g);
  } else {
    for (auto g : cfg.gids()) groups.emplace_back(g);
  }
  return flat::UserInfo(flat::Uid(uid), flat::Gid(gid), std::move(groups), cfg.token());
}

bool ecEncodeTargetChainAvailable(const flat::RoutingInfo &routingInfo, flat::ChainId chainId) {
  const auto *chain = routingInfo.getChain(chainId);
  if (chain == nullptr || chain->targets.empty()) {
    return false;
  }

  return std::any_of(chain->targets.begin(), chain->targets.end(), [&](const auto &chainTarget) {
    const auto *target = routingInfo.getTarget(chainTarget.targetId);
    return target != nullptr && target->publicState == flat::PublicTargetState::SERVING;
  });
}

std::optional<flat::ChainId> getUnavailableEcChain(const flat::RoutingInfo &routingInfo,
                                                   const flat::CrEcMappingInfo &crEcMapping,
                                                   uint32_t groupIdx) {
  auto ecChainTable = routingInfo.getChainTable(crEcMapping.ecChainTableId, crEcMapping.ecChainTableVersion);
  if (ecChainTable == nullptr || ecChainTable->chains.empty()) {
    return flat::ChainId(0);
  }

  auto ecGroupSize = crEcMapping.getEcGroupSize();
  if (ecGroupSize == 0 || ecChainTable->chains.size() < ecGroupSize) {
    return flat::ChainId(0);
  }

  auto ecChainStart = groupIdx * ecGroupSize;
  for (uint32_t ecIdx = 0; ecIdx < ecGroupSize; ++ecIdx) {
    auto chainIdx = (ecChainStart + ecIdx) % ecChainTable->chains.size();
    auto ecChainId = ecChainTable->chains[chainIdx];
    if (!ecEncodeTargetChainAvailable(routingInfo, ecChainId)) {
      return ecChainId;
    }
  }

  return std::nullopt;
}

template <typename BgOp, typename... Args>
CoTask<void> runBg(EcWorkerOperatorImpl &impl, Args &&...args) {
  BgOp op(impl);
  auto guard = op.startRecord();
  if (auto r = co_await op.handle(std::forward<Args>(args)...); UNLIKELY(!r)) {
    if (r.error().code() == KvServiceCode::kNotPrimary) {
      guard.report(true);
      LOG_OP_DBG(op, "Self is not primary");
    } else {
      guard.reportWithCode(r.error().code());
      LOG_OP_ERR(op, "Failed: {}", r.error());
    }
  } else {
    guard.report(true);
  }
}
}  // namespace

bool ecEncodeTargetChainsAvailable(const flat::RoutingInfo &routingInfo,
                                   const flat::CrEcMappingInfo &crEcMapping,
                                   uint32_t groupIdx) {
  return !getUnavailableEcChain(routingInfo, crEcMapping, groupIdx).has_value();
}

bool ecEncodeSourceChainAvailable(const flat::RoutingInfo &routingInfo, flat::ChainId chainId) {
  const auto *chain = routingInfo.getChain(chainId);
  if (chain == nullptr || chain->targets.empty()) {
    return false;
  }

  // One usable replica is enough: reads and the conversion commit both go through the
  // normal storage client paths, which only pick SERVING targets and let chain forwarding
  // skip non-serving successors. Requiring every target would stall conversion for the
  // whole cluster whenever a spare replica is offline (site cutover, long disk outage),
  // even though every chunk is still reachable and writable through the surviving replicas.
  return std::any_of(chain->targets.begin(), chain->targets.end(), [&](const auto &chainTarget) {
    if (chainTarget.publicState != flat::PublicTargetState::SERVING) {
      return false;
    }

    const auto *target = routingInfo.getTarget(chainTarget.targetId);
    if (target == nullptr || !target->nodeId.has_value()) {
      return false;
    }

    const auto *node = routingInfo.getNode(*target->nodeId);
    return node != nullptr && node->status == flat::NodeStatus::HEARTBEAT_CONNECTED;
  });
}

std::optional<flat::ChainId> getUnservingGcChain(const flat::RoutingInfo &routingInfo,
                                                 flat::ChainId crChainId,
                                                 const storage::client::blob::GcInfo &gcInfo) {
  if (!storage::client::blob::chainAvailable(routingInfo, crChainId)) {
    return crChainId;
  }
  auto ecChains = storage::client::blob::getECChains(routingInfo,
                                                     gcInfo.ecTableId,
                                                     gcInfo.ecTableVersion,
                                                     gcInfo.ecChainStart,
                                                     gcInfo.ecChainCnt,
                                                     gcInfo.shuffleSeed);
  if (!ecChains) {
    return flat::ChainId(0);
  }
  for (auto ecChain : *ecChains) {
    if (!storage::client::blob::chainAvailable(routingInfo, ecChain)) {
      return ecChain;
    }
  }
  return std::nullopt;
}

bool ecConvertMappingEnabled(const std::vector<uint32_t> &convertMappingIds, flat::CrEcMappingId mappingId) {
  return std::find(convertMappingIds.begin(), convertMappingIds.end(), mappingId.toUnderType()) !=
         convertMappingIds.end();
}

EcWorkerOperatorImpl::EcWorkerOperatorImpl(EcWorkerServer &server, const EcWorkerConfig &config)
    : server_(server),
      config_(config),
      resyncCoordPool_(config_.resync_coordinator_pool(), "ResyncCoordinatorPool"),
      resyncRunner_(server_.tpg().bgThreadPool()),
      backgroundRunner_(server_.tpg().bgThreadPool()),
      kvEngine_(kv::HybridKvEngine::from(config_.kv_engine(), "ec_worker")),
      userInfo_(generateUserInfo(config.user_info())),
      reconstructRdmabufPool_(net::RDMABufPool::create(
          config.ec_resync().reconstruct_buffer_size() * config.ec_resync().reconstruct_batch_size(),
          config.ec_resync().reconstruct_buffer_num() / config.ec_resync().reconstruct_batch_size())),
      eventTrace_(config.event_trace_log()) {
  storageUserInfo_ = userInfo_;
  storageUserInfo_.uid = storage::kEcWorkerUid;
  ecExecutor_ = std::make_shared<EcExecutor>(config_.ec_convert(), storageUserInfo_);
  backgroundRunner_.start("EcScan",
                          folly::partial(&EcWorkerOperatorImpl::scanEcTaskSync, this),
                          config_.ec_convert().chunk_scan_interval_getter());
  resyncCoordPool_.start();
  backgroundRunner_.start("ResyncScan",
                          folly::partial(&EcWorkerOperatorImpl::startEcResync, this),
                          config_.ec_resync().resync_target_scan_interval_getter());
  backgroundRunner_.start("GcScan",
                          folly::partial(&EcWorkerOperatorImpl::scanGc, this),
                          config_.ec_convert().gc_scan_interval_getter());
  backgroundRunner_.start("ValidateBlob",
                          folly::partial(&EcWorkerOperatorImpl::validateBlob, this),
                          config_.ec_validate().validate_interval_getter());
}

EcWorkerOperatorImpl::~EcWorkerOperatorImpl() = default;

auto EcWorkerOperatorImpl::stop() -> CoTask<void> {
  // reject new submissions and cancel in-flight encode tasks first (non-blocking), so the
  // scan coroutine's blocking join on the executor returns quickly.
  ecExecutor_->requestStop();
  // stop the background scanners before touching resyncCoordMap_: startEcResync runs in
  // the background runner and mutates the map, stopAll() waits it out.
  co_await backgroundRunner_.stopAll();
  for (auto &[_, coord] : resyncCoordMap_) {
    coord->stop();
  }
  co_await resyncRunner_.stopAll();
  resyncCoordPool_.stopAndJoin();
  ecExecutor_->terminate();
}

kv::FDBRetryStrategy EcWorkerOperatorImpl::createRetryStrategy() {
  return kv::FDBRetryStrategy({config_.kv_transaction_retry().max_backoff(),
                               config_.kv_transaction_retry().max_retry_count(),
                               /*retryMaybeCommitted=*/true});
}

CoTryTask<Void> EcWorkerOperatorImpl::persistTargetData(flat::ChainId chainId,
                                                        kv::IReadWriteTransaction &txn,
                                                        const ResyncChainStatus &data) {
  auto key = getResyncStatusKey(chainId);
  CO_RETURN_ON_ERROR(co_await data.store(txn, key));
  // Maintain the resync-active index in the same transaction: the active key exists iff
  // the chain is in a non-NORMAL (resyncing) state, so scanners can list only the
  // resyncing chains instead of the whole status prefix.
  auto activeKey = getResyncActiveKey(chainId);
  if (data.state == ChainResyncState::NORMAL) {
    CO_RETURN_ON_ERROR(co_await txn.clear(activeKey));
  } else {
    CO_RETURN_ON_ERROR(co_await txn.set(activeKey, {}));
  }
  co_return Void{};
}

void EcWorkerOperatorImpl::checkAndStartResyncCoordinator(flat::ChainId cid,
                                                          flat::CrEcMappingId mid,
                                                          flat::NodeId nid) {
  if (resyncCoordMap_.find(cid) == resyncCoordMap_.end()) {
    auto coord = std::make_shared<ResyncCoordinator>(this, cid, mid, nid);
    resyncCoordMap_[cid] = coord;
    resyncRunner_.startOnce(fmt::format("ResyncCoordinator-{}", cid), [coord] { return coord->start(); });
  }
}

void EcWorkerOperatorImpl::removeTerminatedResyncCoordinator() {
  for (auto it = resyncCoordMap_.begin(); it != resyncCoordMap_.end();) {
    if (!it->second->ownsChain()) {
      it->second->stop();
    }
    if (it->second->terminated()) {
      it = resyncCoordMap_.erase(it);
    } else {
      ++it;
    }
  }
}

std::shared_ptr<::hf3fs::client::MgmtdClient> EcWorkerOperatorImpl::getMgmtdClient() {
  return server_.getMgmtdClient();
}

std::shared_ptr<::hf3fs::client::MgmtdClientForServer> EcWorkerOperatorImpl::getMgmtdClientForServer() {
  return server_.getMgmtdClientForServer();
}

std::shared_ptr<storage::client::StorageClient> EcWorkerOperatorImpl::getStorageClient() {
  return server_.getStorageClient();
}

flat::UserInfo EcWorkerOperatorImpl::getUserInfo() { return userInfo_; }

std::shared_ptr<net::RDMABufPool> EcWorkerOperatorImpl::getReconstructRdmabufPool() { return reconstructRdmabufPool_; }

std::vector<BackupDiskConfig> EcWorkerOperatorImpl::getBackupDisks() { return config_.backup_disks(); }

std::pair<uint64_t, uint64_t> EcWorkerOperatorImpl::getResyncChainIdRange() {
  return std::make_pair(config_.ec_resync().min_resync_chain_id(), config_.ec_resync().max_resync_chain_id());
}

std::pair<uint64_t, uint64_t> EcWorkerOperatorImpl::getResyncTargetIdRange() {
  return std::make_pair(config_.ec_resync().min_resync_target_id(), config_.ec_resync().max_resync_target_id());
}

flat::NodeId EcWorkerOperatorImpl::getNodeId() { return server_.appInfo().nodeId; }

bool EcWorkerOperatorImpl::isEcTargetId(flat::TargetId tid) {
  return tid < config_.ec_resync().min_resync_target_id() || tid >= config_.ec_resync().max_resync_target_id();
}

CoTask<void> EcWorkerOperatorImpl::startEcResync() {
  removeTerminatedResyncCoordinator();
  auto ri = getMgmtdClient()->getRoutingInfo()->raw();
  auto storageNodeId = toStorageNodeId(getNodeId());
  for (auto &[_, crEcMapping] : ri->crEcMappings) {
    auto chainTable = ri->getChainTable(crEcMapping.ecChainTableId, crEcMapping.ecChainTableVersion);
    size_t badChainCount = 0;
    flat::ChainId badChainExample{0};
    for (auto chainId : chainTable->chains) {
      auto chain = ri->getChain(chainId);
      auto ecTargetId = flat::TargetId{0};
      size_t ecTargetCount = 0;
      for (auto &target : chain->targets) {
        if (isEcTargetId(target.targetId)) {
          ecTargetId = target.targetId;
          ecTargetCount++;
        }
      }
      if (ecTargetCount != 1) {
        badChainCount++;
        if (badChainExample == 0) {
          badChainExample = chainId;
        }
        continue;
      }
      auto ti = ri->getTarget(ecTargetId);
      if (ti->nodeId == storageNodeId) {
        checkAndStartResyncCoordinator(chainId, crEcMapping.crEcMappingId, storageNodeId);
      }
    }
    if (badChainCount > 0) {
      XLOGF(CRITICAL,
            "startEcResync: {} chains in chain table {} do not have exactly 1 ec target (e.g. chain {}), "
            "check ec_resync target id range config",
            badChainCount,
            crEcMapping.ecChainTableId,
            badChainExample);
    }
  }
  co_return;
}

std::optional<flat::NodeId> getOwnerForCrChain(const flat::RoutingInfo &routingInfo, flat::ChainId chainId) {
  auto chainInfo = routingInfo.getChain(chainId);
  auto targets = chainInfo->targets;
  size_t maxHash = 0;
  flat::NodeId owner{};
  bool hasEmptyNodeId = false;
  for (const auto &target : targets) {
    auto targetInfo = routingInfo.getTarget(target.targetId);
    if (targetInfo->nodeId) {
      auto hash = folly::hash::hash_combine(chainId, targetInfo->nodeId);
      if (hash >= maxHash) {
        maxHash = hash;
        owner = *targetInfo->nodeId;
      }
    } else {
      hasEmptyNodeId = true;
    }
  }
  return hasEmptyNodeId ? std::nullopt : std::optional<flat::NodeId>(owner);
}

std::vector<std::shared_ptr<JobInfo>> EcWorkerOperatorImpl::getEncodeTasks(const storage::ChunkMetaVector &metas,
                                                                           const flat::CrEcMappingInfo &crEcMapping,
                                                                           flat::ChainId chainId,
                                                                           uint32_t groupIdx,
                                                                           int maxQueue) {
  int actualQueued = 0;
  std::vector<std::shared_ptr<JobInfo>> jobs;
  for (auto &meta : metas) {
    if (meta.length >= config_.ec_convert().min_convert_size()) {
      auto info = std::make_shared<JobInfo>();
      info->chainId = chainId;
      info->chunkId = meta.chunkId;
      info->ecTableId = crEcMapping.ecChainTableId;
      info->ecTableVersion = crEcMapping.ecChainTableVersion;
      info->ecChainStart = groupIdx * crEcMapping.getEcGroupSize();
      info->encodingArgs = crEcMapping.encodingArgs;
      info->timestamp = meta.timestamp;
      jobs.push_back(std::move(info));
      actualQueued++;
      if (actualQueued == maxQueue) break;
    } else {
      ecEncodeSmallChunkCount.addSample(1);
    }
  }
  return jobs;
}

std::vector<std::pair<flat::ChainId, uint32_t>> EcWorkerOperatorImpl::getEcChains(
    const flat::RoutingInfo &routingInfo,
    const flat::CrEcMappingInfo &crEcMapping) {
  std::vector<std::pair<flat::ChainId, uint32_t>> chainIds;
  auto chainTable = routingInfo.getChainTable(crEcMapping.crChainTableId, crEcMapping.crChainTableVersion);
  for (uint32_t inGroupIdx = 0; inGroupIdx < crEcMapping.crGroupSize; inGroupIdx++) {
    for (uint32_t groupIdx = 0; groupIdx < chainTable->chains.size() / crEcMapping.crGroupSize; groupIdx++) {
      auto chainId = chainTable->chains[groupIdx * crEcMapping.crGroupSize + inGroupIdx];
      auto owner = getOwnerForCrChain(routingInfo, chainId);
      if (owner && *owner == toStorageNodeId(getNodeId())) {
        chainIds.push_back(std::make_pair(chainId, groupIdx));
      }
    }
  }
  return chainIds;
}

std::vector<std::pair<flat::ChainId, std::vector<flat::ChainId>>> EcWorkerOperatorImpl::getCrEcChainGroups(
    const flat::RoutingInfo &routingInfo,
    const flat::CrEcMappingInfo &crEcMapping) {
  std::vector<std::pair<flat::ChainId, std::vector<flat::ChainId>>> chainGroups;
  auto chainTable = routingInfo.getChainTable(crEcMapping.crChainTableId, crEcMapping.crChainTableVersion);
  auto ecChainTable = routingInfo.getChainTable(crEcMapping.ecChainTableId, crEcMapping.ecChainTableVersion);
  // EC chains of a CR group are a contiguous segment [g*ecGroupSize, (g+1)*ecGroupSize) of the
  // EC chain table: wrap-around must never happen. Blob.h getECChains
  // %-wraps as defense, so an EC chain table too small for the last group would silently yield a
  // different chain set than the one encode used — fail loudly instead of scanning the wrong set.
  XLOGF_IF(FATAL,
           chainTable == nullptr || ecChainTable == nullptr,
           "getCrEcChainGroups: missing chain table for crEcMapping (cr {}@{}, ec {}@{})",
           crEcMapping.crChainTableId,
           crEcMapping.crChainTableVersion,
           crEcMapping.ecChainTableId,
           crEcMapping.ecChainTableVersion);
  auto ecGroupSize = crEcMapping.getEcGroupSize();
  auto numGroups = chainTable->chains.size() / crEcMapping.crGroupSize;
  XLOGF_IF(FATAL,
           numGroups * ecGroupSize > ecChainTable->chains.size(),
           "getCrEcChainGroups: crEcMapping (cr {}@{}, ec {}@{}) EC chain table has {} chains, too small for {} CR "
           "groups x ecGroupSize {}",
           crEcMapping.crChainTableId,
           crEcMapping.crChainTableVersion,
           crEcMapping.ecChainTableId,
           crEcMapping.ecChainTableVersion,
           ecChainTable->chains.size(),
           numGroups,
           ecGroupSize);
  for (uint32_t inGroupIdx = 0; inGroupIdx < crEcMapping.crGroupSize; inGroupIdx++) {
    for (uint32_t groupIdx = 0; groupIdx < numGroups; groupIdx++) {
      auto chainId = chainTable->chains[groupIdx * crEcMapping.crGroupSize + inGroupIdx];
      auto owner = getOwnerForCrChain(routingInfo, chainId);
      if (owner && *owner == toStorageNodeId(getNodeId())) {
        auto ecStartIdx = groupIdx * ecGroupSize;
        auto ecEndIdx = (groupIdx + 1) * ecGroupSize;
        std::vector<flat::ChainId> ecChainIds(ecChainTable->chains.begin() + ecStartIdx,
                                              ecChainTable->chains.begin() + ecEndIdx);
        chainGroups.emplace_back(chainId, std::move(ecChainIds));
      }
    }
  }
  return chainGroups;
}

CoTryTask<EcWorkerOperatorImpl::ChainStats> EcWorkerOperatorImpl::getStats(flat::ChainId chainId) {
  auto storageClient = reinterpret_cast<storage::client::blob::StorageClientBlobImpl *>(getStorageClient().get());

  auto startTime = tracker_[chainId].getSuccessTime();
  auto range = storage::TimestampRange{startTime, UtcTime::max()};
  int64_t maxChunksToScan = config_.ec_convert().flow_control_scan(), scanned = 0, numNewChunks = 0;
  UtcTime lastTimestamp;

  while (true) {
    auto op = storageClient->createListCRChunksByTimestampOp(chainId, range, 512);
    auto res = co_await storageClient->listChunks({&op, 1}, storageUserInfo_);
    if (res.hasError() || op.failure()) {
      XLOGF(ERR, "error while scan (op): {}", op.status());
      co_return makeError(op.status());
    }
    if (!op.result.chunkMetaVec.empty()) {
      auto idx = std::min((int64_t)op.result.chunkMetaVec.size(), maxChunksToScan) - 1;
      for (int k = 0; k <= idx; k++) {
        if (op.result.chunkMetaVec[k].timestamp > lastTimestamp_[chainId]) {
          numNewChunks++;
        }
      }
      lastTimestamp = op.result.chunkMetaVec[idx].timestamp;
      maxChunksToScan -= idx + 1;
      scanned += idx + 1;
    }
    if (maxChunksToScan <= 0) {
      break;
    }
    if (op.nextTimestampRange) {
      range = *op.nextTimestampRange;
    } else {
      break;
    }
  }

  ChainStats stats;
  stats.remainChunks = scanned;
  stats.newChunks = numNewChunks;
  co_return stats;
}

CoTask<void> EcWorkerOperatorImpl::scanEcTaskSync() {
  if (!config_.ec_convert().enable_scan()) {
    co_return;
  }
  co_await folly::coro::sleep(
      std::chrono::milliseconds(folly::Random::rand32(0, config_.ec_convert().chunk_scan_interval().asMs().count())));
  XLOGF(INFO, "start scanEcTask");
  const auto &cancelToken = co_await folly::coro::co_current_cancellation_token;
  auto storageClient = reinterpret_cast<storage::client::blob::StorageClientBlobImpl *>(getStorageClient().get());
  auto routingInfo = getMgmtdClient()->getRoutingInfo()->raw();
  int queued = 0, expectedQueue = config_.ec_convert().queue_batch_size(), chainCount = 0;
  int64_t remainBlobCount = 0, newBlobCount = 0;
  robin_hood::unordered_map<flat::ChainId, std::vector<std::shared_ptr<JobInfo>>> chainJobs;
  auto convertMappingIds = config_.ec_convert().convert_mapping_ids();
  for (auto &[_, crEcMapping] : routingInfo->crEcMappings) {
    if (!ecConvertMappingEnabled(convertMappingIds, crEcMapping.crEcMappingId)) {
      XLOGF(INFO, "skip EC encode for mapping {}: not in convert_mapping_ids", crEcMapping.crEcMappingId);
      continue;
    }
    auto chainIds = getEcChains(*routingInfo, crEcMapping);
    robin_hood::unordered_map<uint32_t, bool> groupAvailable;
    std::vector<std::pair<flat::ChainId, uint32_t>> availableChainIds;
    availableChainIds.reserve(chainIds.size());
    for (auto &[chainId, groupIdx] : chainIds) {
      auto [it, inserted] = groupAvailable.try_emplace(groupIdx, true);
      if (inserted) {
        auto unavailableEcChain = getUnavailableEcChain(*routingInfo, crEcMapping, groupIdx);
        it->second = !unavailableEcChain.has_value();
        if (unavailableEcChain) {
          XLOGF(INFO,
                "skip EC encode for mapping {}, group {}, unavailable EC chain {}",
                crEcMapping.crEcMappingId,
                groupIdx,
                *unavailableEcChain);
        }
      }
      if (!it->second) {
        ecEncodeUnavailableChainCount.addSample(1);
      } else if (!ecEncodeSourceChainAvailable(*routingInfo, chainId)) {
        XLOGF(INFO,
              "skip EC encode for mapping {}, group {}, source chain {}: no serving target on a "
              "heartbeat-connected node",
              crEcMapping.crEcMappingId,
              groupIdx,
              chainId);
        ecEncodeUnavailableChainCount.addSample(1);
      } else {
        availableChainIds.push_back({chainId, groupIdx});
      }
    }
    chainIds = std::move(availableChainIds);
    // Avoid favoring the same chains when the scan's queue budget is exhausted.
    std::shuffle(chainIds.begin(), chainIds.end(), folly::ThreadLocalPRNG{});

    for (auto &[chainId, _] : chainIds) {
      if (cancelToken.isCancellationRequested()) co_return;
      tracker_.try_emplace(chainId);
    }

    robin_hood::unordered_map<flat::ChainId, int> maxConvertMap;
    for (auto &[chainId, _] : chainIds) {
      if (cancelToken.isCancellationRequested()) co_return;
      maxConvertMap[chainId] = config_.ec_convert().max_queue_per_chain();
      if (config_.ec_convert().flow_control()) {
        auto statRes = co_await getStats(chainId);
        if (statRes.hasValue()) {
          remainBlobCount += statRes->remainChunks;
          newBlobCount += statRes->newChunks;
          int expectedConvert =
              std::max(0,
                       (int)(config_.ec_convert().flow_control_remain_coeff() * statRes->remainChunks -
                             config_.ec_convert().flow_control_new_coeff() * statRes->newChunks));
          int maxConvert = std::min(config_.ec_convert().max_queue_per_chain(), expectedConvert);
          maxConvertMap[chainId] = maxConvert;
        }
      }
    }
    chainCount += maxConvertMap.size();

    UtcTime end = UtcTime::now() - config_.ec_convert().convert_older_than();
    for (auto &[chainId, groupIdx] : chainIds) {
      if (cancelToken.isCancellationRequested()) co_return;
      auto startTime = tracker_[chainId].getSuccessTime();
      if (startTime >= end) continue;
      auto range = storage::TimestampRange{startTime, end};

      int chainQueued = 0, expectedChainQueue = std::min(expectedQueue - queued, maxConvertMap[chainId]);
      while (true) {
        if (cancelToken.isCancellationRequested()) co_return;
        auto maxQueue = expectedChainQueue - chainQueued;
        auto batchSize = std::min(config_.ec_convert().list_cr_chunks_batch_size(), maxQueue);
        if (batchSize == 0) break;
        auto op = storageClient->createListCRChunksByTimestampOp(chainId, range, batchSize);
        auto res = co_await storageClient->listChunks({&op, 1}, storageUserInfo_);
        if (res.hasError() || op.failure()) {
          XLOGF(ERR, "error while scan (op): {}", op.status());
          break;
        } else {
          auto jobs = getEncodeTasks(op.result.chunkMetaVec, crEcMapping, chainId, groupIdx, maxQueue);
          if (!jobs.empty()) {
            for (const auto &job : jobs) {
              auto submitResult = co_await ecExecutor_->submit(this, job);
              if (UNLIKELY(!submitResult)) {
                ecEncodeSubmitFailCount.addSample(1);
              }
            }
            chainQueued += jobs.size();
            chainJobs[chainId].insert(chainJobs[chainId].end(),
                                      std::make_move_iterator(jobs.begin()),
                                      std::make_move_iterator(jobs.end()));
          }
          if (chainQueued == expectedChainQueue || !op.nextTimestampRange) break;
          range = *op.nextTimestampRange;
        }
      }
      monitor::TagSet tag{{monitor::TagKey::kTag, std::to_string(chainId)}};
      ecEncodeEncodedBlobCount.getRecoderWithTag(tag)->set(chainQueued);
      ecEncodeExpectedBlobCount.getRecoderWithTag(tag)->set(expectedChainQueue);
      queued += chainQueued;
      if (queued == expectedQueue) {
        break;
      }
    }
  }

  ecExecutor_->join();
  for (const auto &[chainId, chainJobVec] : chainJobs) {
    for (const auto &jobInfo : chainJobVec) {
      if (jobInfo->success) {
        tracker_[chainId].updateSuccessTime(jobInfo->timestamp);
      } else {
        break;
      }
    }
  }

  ecEncodeRemainBlobCount.set(remainBlobCount);
  ecEncodeNewBlobCount.set(newBlobCount);
  ecEncodeChainCount.set(chainCount);
  ecEncodeBlobCount.set(queued);
  XLOGF(INFO, "end scanEcTask, queued {}, expected {}", queued, expectedQueue);
  co_return;
}

std::vector<flat::ChainId> EcWorkerOperatorImpl::getGcChains(const flat::RoutingInfo &routingInfo,
                                                             const flat::CrEcMappingInfo &crEcMapping) {
  std::vector<flat::ChainId> chainIds;
  auto chainTable = routingInfo.getChainTable(crEcMapping.crChainTableId, crEcMapping.crChainTableVersion);
  if (chainTable == nullptr) {
    return chainIds;
  }

  for (auto chainId : chainTable->chains) {
    auto chainInfo = routingInfo.getChain(chainId);
    if (chainInfo == nullptr) {
      continue;
    }

    uint64_t maxTargetId = 0;
    for (const auto &target : chainInfo->targets) {
      auto targetInfo = routingInfo.getTarget(target.targetId);
      if (targetInfo->nodeId) {
        auto nodeInfo = routingInfo.getNode(*targetInfo->nodeId);
        if (nodeInfo->status == flat::NodeStatus::HEARTBEAT_CONNECTED) {
          maxTargetId = std::max(maxTargetId, uint64_t(target.targetId));
        }
      }
    }
    if (maxTargetId != 0) {
      auto target = routingInfo.getTarget(flat::TargetId(maxTargetId));
      if (target->nodeId.has_value() && target->nodeId.value() == toStorageNodeId(getNodeId())) {
        chainIds.push_back(chainId);
      }
    }
  }

  return chainIds;
}

CoTask<void> EcWorkerOperatorImpl::scanGc() {
  co_await folly::coro::sleep(
      std::chrono::milliseconds(folly::Random::rand32(0, config_.ec_convert().gc_scan_interval().asMs().count())));
  XLOGF(INFO, "start scanGc");
  const auto &cancelToken = co_await folly::coro::co_current_cancellation_token;
  auto storageClient = reinterpret_cast<storage::client::blob::StorageClientBlobImpl *>(getStorageClient().get());
  auto routingInfo = getMgmtdClient()->getRoutingInfo()->raw();
  for (auto &[_, crEcMapping] : routingInfo->crEcMappings) {
    UtcTime end = UtcTime::now() - config_.ec_convert().gc_older_than();
    UtcTime startedEnd = UtcTime::now() - config_.ec_convert().gc_started_older_than();

    auto chainIds = getGcChains(*routingInfo, crEcMapping);
    for (auto chainId : chainIds) {
      if (!storage::client::blob::chainAvailable(*routingInfo, chainId)) {
        XLOGF(INFO, "skip GC scan of chain {}: chain is not serving", chainId);
        ecGcUnavailableChainSkipCount.addSample(1);
        continue;
      }
      size_t skippedBlobs = 0;
      std::optional<flat::ChainId> lastUnservingChain;
      std::optional range = storage::ChunkIdRange{storage::client::blob::blobIdRange().first,
                                                  storage::client::blob::blobIdRange().second,
                                                  1024};
      while (range) {
        if (cancelToken.isCancellationRequested()) co_return;
        auto listOp =
            storageClient->createListGCInfos(chainId, range->begin, range->end, range->maxNumChunkIdsToProcess);
        auto listRes = co_await storageClient->listGCInfos({&listOp, 1}, storageUserInfo_);
        if (listRes.hasError()) {
          XLOGF(ERR, "error while list GC (res): {}", listRes.error());
          break;
        } else if (listOp.failure()) {
          XLOGF(ERR, "error while list GC (op): {}", listOp.status());
          break;
        } else {
          std::vector<storage::client::blob::GCIO> gcios;
          for (auto &gcInfo : listOp.result->gcInfos) {
            // Entries with started=true are leftovers of an interrupted/failed GC: the protection
            // window has already elapsed (startGC only runs after it), so wait only the shorter
            // gc_started_older_than window before retrying. Entries with started=false still need
            // to wait out the gc_older_than window.
            if ((gcInfo.gcInfo.started && gcInfo.gcInfo.timestamp < startedEnd) || gcInfo.gcInfo.timestamp < end) {
              if (auto unserving = getUnservingGcChain(*routingInfo, chainId, gcInfo.gcInfo)) {
                ++skippedBlobs;
                lastUnservingChain = unserving;
                continue;
              }
              auto gcOp = storageClient->createGCIO(chainId, gcInfo.blobId, gcInfo.gcInfo);
              gcios.push_back(gcOp);
              appendTraceLog(EcWorkerEventTrace{
                  .nodeId = getNodeId(),
                  .eventType = EventType::GC,
                  .chainId = chainId,
                  .blobId = gcInfo.blobId,
              });
            }
          }
          if (!gcios.empty()) {
            auto gcRes = co_await storageClient->batchGC({gcios.begin(), gcios.end()}, storageUserInfo_);
            if (gcRes.hasError()) {
              XLOGF(ERR, "error while GC (res): {}", gcRes.error());
            } else {
              for (auto &gcio : gcios) {
                if (gcio.failure()) {
                  XLOGF(ERR, "error while GC (op): {}", gcio.status());
                }
              }
            }
          }
        }
        range = listOp.result->nextRange;
      }
      if (skippedBlobs != 0) {
        XLOGF(INFO,
              "skip GC of {} blobs on chain {}: chains not serving, e.g. {}",
              skippedBlobs,
              chainId,
              *lastUnservingChain);
        ecGcUnavailableChainSkipCount.addSample(skippedBlobs);
      }
    }
  }
  co_return;
}

CoTask<void> EcWorkerOperatorImpl::validateBlob() {
  XLOGF(INFO, "start validateBlob");
  const auto &cancelToken = co_await folly::coro::co_current_cancellation_token;
  auto storageClient = reinterpret_cast<storage::client::blob::StorageClientBlobImpl *>(getStorageClient().get());
  auto routingInfo = getMgmtdClient()->getRoutingInfo()->raw();
  ecValidateErrorChunksCount.set(0);
  ecValidateUnverifiedChunksCount.set(0);
  uint64_t totalUnverifiedChunks = 0;
  for (auto &[_, crEcMapping] : routingInfo->crEcMappings) {
    auto chainGroups = getCrEcChainGroups(*routingInfo, crEcMapping);
    auto remainingChains = chainGroups.size();
    ecValidateRemainingChainsCount.set(remainingChains);
    for (auto &[crChainId, ecChainIds] : chainGroups) {
      uint64_t processedChunks = 0;
      uint64_t unverifiedChunks = 0;
      uint64_t corruptChunks = 0;
      std::set<flat::ChainId> failedEcChains;
      // The chain counts as fully checked only if every page succeeded and no blob was
      // left unverified this round.
      bool allPagesChecked = true;
      auto range = storage::client::blob::blobIdRange();
      auto blobIdRange = storage::ChunkIdRange{storage::ChunkId(range.first), storage::ChunkId(range.second), 128};
      ecValidateProcessedChunksCount.set(processedChunks);
      while (true) {
        if (cancelToken.isCancellationRequested()) co_return;
        auto checkOp = storageClient->createCheckBlobsOp(crChainId,
                                                         ecChainIds,
                                                         blobIdRange.begin,
                                                         blobIdRange.end,
                                                         blobIdRange.maxNumChunkIdsToProcess);
        auto checkRes = co_await storageClient->batchCheckBlobs({&checkOp, 1}, storageUserInfo_);
        if (checkRes.hasError()) {
          ecValidateCheckFailCount.addSample(1);
          XLOGF(ERR, "validateBlob checkBlobs res failed: {}", checkRes.error());
          co_return;
        }
        if (checkOp.result.hasError()) {
          ecValidateCheckFailCount.addSample(1);
          XLOGF(ERR, "validateBlob checkBlobs op failed: {}", checkOp.result.error());
          allPagesChecked = false;
          break;
        }
        for (auto &corrupt : checkOp.result->corruptBlobs) {
          ecValidateErrorChunksCount.set(1);
          XLOGF(DFATAL, "validateBlob found corruption!!! {}", corrupt.message);
        }
        corruptChunks += checkOp.result->corruptBlobs.size();
        failedEcChains.insert(checkOp.result->failedEcChains.begin(), checkOp.result->failedEcChains.end());
        unverifiedChunks += checkOp.result->unverifiedBlobs.size();
        totalUnverifiedChunks += checkOp.result->unverifiedBlobs.size();
        // Update the metric as the scan goes so an early exit (e.g. a failed
        // batchCheckBlobs) doesn't drop the counts accumulated so far.
        ecValidateUnverifiedChunksCount.set(totalUnverifiedChunks);
        processedChunks += checkOp.numProcessedChunks();
        ecValidateProcessedChunksCount.set(processedChunks);
        if (checkOp.result->nextRange) {
          blobIdRange = *checkOp.result->nextRange;
        } else {
          break;
        }
      }
      if (unverifiedChunks > 0 || !failedEcChains.empty()) {
        XLOGF(WARN,
              "validateBlob crChain {} skipped {} unverified blobs this round (chain set mismatch, unresolvable blob "
              "chains, or failed to list ec chains [{}]), will rescan next round",
              crChainId,
              unverifiedChunks,
              fmt::join(failedEcChains.begin(), failedEcChains.end(), ","));
      }
      if (allPagesChecked && unverifiedChunks == 0) {
        auto now = UtcTime::now();
        monitor::TagSet tag{{monitor::TagKey::kTag, std::to_string(crChainId)}};
        ecValidateLastFullCheckTime.getRecoderWithTag(tag)->set(now.toSeconds());
        XLOGF(INFO,
              "validateBlob crChain {} fully checked at {}: {} blobs, {} corrupt",
              crChainId,
              now,
              processedChunks,
              corruptChunks);
      }
      remainingChains--;
      ecValidateRemainingChainsCount.set(remainingChains);
    }
  }
  co_return;
}

}  // namespace hf3fs::ec_worker::server
