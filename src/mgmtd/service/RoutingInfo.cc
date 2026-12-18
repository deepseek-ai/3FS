#include "RoutingInfo.h"

#include "MgmtdConfig.h"
#include "core/utils/ServiceOperation.h"
#include "helpers.h"

namespace hf3fs::mgmtd {

RoutingInfo::RoutingInfo()
    : nodeMap_(std::make_shared<NodeMap>()) {}

void RoutingInfo::applyChainTargetChanges(core::ServiceOperation &ctx,
                                          const std::vector<flat::ChainInfo> &changedChains) {
  for (const auto &chain : changedChains) {
    const auto &oldChain = getChain(chain.chainId);
    XLOG_OP_INFO(ctx,
                 "{} change from {} to {}",
                 chain.chainId,
                 serde::toJsonString(oldChain),
                 serde::toJsonString(chain));
    chains_ = std::move(chains_).set(chain.chainId, chain);
    for (const auto &cti : chain.targets) {
      updateTarget(cti.targetId, [&](auto &ti) { ti.base().publicState = cti.publicState; });
    }
  }
}

void RoutingInfo::updateChain(flat::ChainId cid, const flat::ChainInfo &chain) {
  XLOGF_IF(FATAL, !chains_.count(cid), "cid = {}", cid.toUnderType());
  chains_ = std::move(chains_).set(cid, chain);
}

const flat::ChainInfo &RoutingInfo::getChain(flat::ChainId cid) const {
  auto *p = chains_.find(cid);
  XLOGF_IF(FATAL, !p, "cid = {}", cid.toUnderType());
  return *p;
}

void RoutingInfo::localUpdateTargets(flat::NodeId nodeId,
                                     const std::vector<flat::LocalTargetInfo> &targets,
                                     const MgmtdConfig &config) {
  auto steadyNow = SteadyClock::now();

  auto &orphans = orphanTargetsByNodeId[nodeId];
  for (auto tid : orphans) {
    orphanTargetsByTargetId.erase(tid);
  }
  orphans.clear();

  for (const auto &lti : targets) {
    auto *existing = targets_.find(lti.targetId);
    if (existing) {
      const auto &base = existing->base();

      bool shouldIgnore = [&] {
        if (lti.chainVersion == 0 || !config.heartbeat_ignore_stale_targets()) return false;
        auto chainId = lti.chainId != flat::ChainId{} ? lti.chainId : base.chainId;
        auto *chainPtr = chains_.find(chainId);
        if (!chainPtr) {
          XLOGF(DFATAL, "chain {} is not found! lti: {}, base: {}", chainId, lti, base);
          return true;
        }
        return chainPtr->chainVersion > lti.chainVersion;
      }();

      if (!shouldIgnore) {
        auto copy = *existing;
        auto &copyBase = copy.base();

        bool importantInfoChanged = copyBase.localState != lti.localState || copyBase.nodeId != nodeId;
        if (importantInfoChanged) {
          copy.importantInfoChangedTime = steadyNow;
        }

        copyBase.localState = lti.localState;
        copyBase.nodeId = nodeId;
        copyBase.diskIndex = lti.diskIndex;
        if (lti.chainId != flat::ChainId{} && lti.chainId != copyBase.chainId) {
          XLOGF(WARN, "target {} is moved from {} into {}", lti.targetId, copyBase.chainId, lti.chainId);
          copyBase.chainId = lti.chainId;
        }
        if (copyBase.disabledTimestamp < lti.disabledTimestamp) {
          copyBase.disabled = lti.disabled;
          copyBase.disabledTimestamp = lti.disabledTimestamp;
        }

        targets_ = std::move(targets_).set(lti.targetId, std::move(copy));
      }
    } else {
      // only insert to orphans, not targets
      orphans.insert(lti.targetId);
      auto &ti = orphanTargetsByTargetId[lti.targetId];
      ti = flat::TargetInfo();  // ensure clean state
      ti.targetId = lti.targetId;
      ti.localState = lti.localState;
      ti.nodeId = nodeId;
      ti.diskIndex = lti.diskIndex;
      // usedSize is maintained in HotData only.
      if (ti.disabledTimestamp < lti.disabledTimestamp) {
        ti.disabled = lti.disabled;
        ti.disabledTimestamp = lti.disabledTimestamp;
      }
    }
  }
}

namespace {
TargetInfo makeNewTargetInfo(flat::ChainId cid, const flat::ChainTargetInfo &cti) {
  TargetInfo ti(makeTargetInfo(cid, cti));
  // A brand-new target has no persisted record (UpdateChain REMOVE clears it and fresh ids
  // never had one), so its persisted state is known to be empty. Mark it loaded so that
  // MgmtdTargetInfoPersister can persist targets created after MgmtdTargetInfoLoader
  // finished: the loader only runs once per lease and would never backfill them.
  ti.locationInitLoaded = true;
  return ti;
}
}  // namespace

void RoutingInfo::insertNewChain(const flat::ChainInfo &chain) {
  auto cid = chain.chainId;
  XLOGF_IF(FATAL, chains_.count(cid), "Insert duplicated chain {}", cid.toUnderType());
  chains_ = std::move(chains_).set(cid, chain);
  for (const auto &t : chain.targets) {
    auto tid = t.targetId;
    XLOGF_IF(FATAL, targets_.count(tid), "Insert duplicated target {}", tid.toUnderType());
    targets_ = std::move(targets_).set(tid, makeNewTargetInfo(cid, t));
    eraseOrphanTarget(tid);
  }
  newBornChains[cid] = SteadyClock::now();
}

void RoutingInfo::insertNewTarget(flat::ChainId cid, const flat::ChainTargetInfo &cti) {
  auto tid = cti.targetId;
  XLOGF_IF(FATAL, targets_.count(tid), "Insert duplicated target {}", tid.toUnderType());
  targets_ = std::move(targets_).set(tid, makeNewTargetInfo(cid, cti));
  eraseOrphanTarget(tid);
}

void RoutingInfo::removeTarget(flat::ChainId cid, flat::TargetId tid) {
  auto *p = targets_.find(tid);
  XLOGF_IF(FATAL, !p, "Try to remove unknown target {}", tid.toUnderType());
  XLOGF_IF(FATAL,
           p->base().publicState != flat::PublicTargetState::OFFLINE,
           "Try to remove target {} which is not offlined",
           tid.toUnderType());
  if (chains_.count(cid)) {
    const auto &chain = getChain(cid);
    XLOGF_IF(
        FATAL,
        std::find_if(chain.targets.begin(), chain.targets.end(), [&](const auto &ti) { return ti.targetId == tid; }) !=
            chain.targets.end(),
        "target {} is still present in chain {}",
        tid.toUnderType(),
        cid.toUnderType());
  }
  targets_ = std::move(targets_).erase(tid);
}

Result<bool> RoutingInfo::disableTarget(flat::TargetId tid, UtcTime timestamp) {
  auto *p = targets_.find(tid);
  if (p) {
    if (!p->base().disabled || p->base().disabledTimestamp < timestamp) {
      auto copy = *p;
      copy.base().disabled = true;
      copy.base().disabledTimestamp = timestamp;
      targets_ = std::move(targets_).set(tid, std::move(copy));
      return true;
    }
    return false;
  }
  return makeError(StorageCode::kTargetNotFound);
}

void RoutingInfo::insertNewCrEcMapping(const flat::CrEcMappingInfo &mapping) {
  auto mid = mapping.crEcMappingId;
  XLOGF_IF(FATAL, crEcMappings.contains(mid), "Insert duplicated CrEcMapping {}", mid.toUnderType());
  crEcMappings[mid] = mapping;
}

void RoutingInfo::eraseOrphanTarget(flat::TargetId tid) {
  if (LIKELY(!orphanTargetsByTargetId.contains(tid))) return;
  const auto &oti = orphanTargetsByTargetId[tid];
  XLOGF_IF(FATAL, !oti.nodeId.has_value(), "Unexpected orphan target: {}", serde::toJsonString(oti));
  XLOGF_IF(FATAL,
           !orphanTargetsByNodeId.contains(*oti.nodeId),
           "Unexpected orphan target ref: {}",
           serde::toJsonString(oti));
  auto &set = orphanTargetsByNodeId[*oti.nodeId];
  XLOGF_IF(FATAL, !set.contains(tid), "Unexpected orphan target ref: {}", serde::toJsonString(oti));
  set.erase(tid);
  if (set.empty()) orphanTargetsByNodeId.erase(*oti.nodeId);
  orphanTargetsByTargetId.erase(tid);
}

void RoutingInfo::reset(flat::RoutingInfoVersion routingInfoVersion,
                        NodeMap allNodes,
                        ChainTableMap allChainTables,
                        ChainMap allChains,
                        TargetMap allTargets,
                        CrEcMappingMap allCrEcMappings) {
  XLOGF(INFO, "Reset RoutingInfo to routingInfoVersion {}", routingInfoVersion);

  chainTables.clear();
  newBornChains.clear();
  orphanTargetsByTargetId.clear();
  orphanTargetsByNodeId.clear();

  auto newNodeMap = std::make_shared<NodeMap>();
  for (const auto &[id, sn] : allNodes) {
    newNodeMap->try_emplace(id, sn.base());
  }
  nodeMap_ = std::move(newNodeMap);
  chainTables = std::move(allChainTables);
  chains_ = std::move(allChains);
  targets_ = std::move(allTargets);
  crEcMappings = std::move(allCrEcMappings);
  this->routingInfoVersion = routingInfoVersion;

  for (const auto &[cid, _] : chains_) {
    // avoid update chain too early after restart or the chain status may be not stable
    newBornChains[cid] = SteadyClock::now();
  }
}
}  // namespace hf3fs::mgmtd
