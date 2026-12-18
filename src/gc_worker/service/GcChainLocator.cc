#include "GcChainLocator.h"

#include <folly/hash/Hash.h>
#include <folly/logging/xlog.h>

#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/ChainTable.h"

namespace hf3fs::gc_worker::server {
namespace {

/// Determine which node is the GC owner for a chain by hashing each UPTODATE
/// target's (targetId, nodeId) pair and picking the node with the highest hash.
/// This gives a deterministic, uniform assignment that all GC workers agree on.
/// Returns std::nullopt if no UPTODATE target exists.
std::optional<flat::NodeId> getGcOwnerNode(const flat::ChainInfo &chainInfo, const flat::RoutingInfo &routingInfo) {
  std::optional<flat::NodeId> bestNode;
  uint64_t bestHash = 0;

  for (const auto &t : chainInfo.targets) {
    auto targetInfo = routingInfo.getTarget(t.targetId);
    if (targetInfo == nullptr || !targetInfo->nodeId.has_value()) {
      continue;
    }
    if (targetInfo->localState != flat::LocalTargetState::UPTODATE) {
      continue;
    }
    auto h = folly::hash::hash_combine(uint32_t(t.targetId), uint32_t(targetInfo->nodeId.value()));
    if (!bestNode.has_value() || h > bestHash) {
      bestHash = h;
      bestNode = targetInfo->nodeId.value();
    }
  }
  return bestNode;
}

}  // namespace

robin_hood::unordered_set<flat::ChainId> GcChainLocator::buildGcChainSet(const flat::RoutingInfo &routingInfo) const {
  robin_hood::unordered_set<flat::ChainId> gcChains;
  for (const auto &[chainId, _] : routingInfo.chains) {
    gcChains.insert(chainId);
  }
  for (const auto &[_, mapping] : routingInfo.crEcMappings) {
    auto *ecTable = routingInfo.getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
    if (ecTable != nullptr) {
      for (auto chainId : ecTable->chains) {
        gcChains.erase(chainId);
      }
    }
  }
  return gcChains;
}

robin_hood::unordered_map<flat::ChainId, flat::ChainTableId> GcChainLocator::buildChainToTableMap(
    const flat::RoutingInfo &routingInfo) const {
  robin_hood::unordered_map<flat::ChainId, flat::ChainTableId> result;
  for (const auto &[tableId, versions] : routingInfo.chainTables) {
    for (const auto &[_, table] : versions) {
      for (auto chainId : table.chains) {
        result[chainId] = tableId;
      }
    }
  }
  // Keep the existing assignment for configured tables when chain tables overlap.
  for (const auto &[tableId, _] : chainTableToTables_) {
    auto *chainTable = routingInfo.getChainTable(tableId);
    if (chainTable == nullptr) {
      continue;
    }
    for (auto chainId : chainTable->chains) {
      result[chainId] = tableId;
    }
  }
  return result;
}

std::vector<flat::NodeId> GcChainLocator::getLocalStorageNodeIds(const flat::RoutingInfo &routingInfo) const {
  std::vector<flat::NodeId> result;
  for (const auto &[nodeId, nodeInfo] : routingInfo.nodes) {
    if (nodeInfo.type == flat::NodeType::STORAGE && nodeInfo.app.hostname == hostname_ &&
        nodeInfo.status == flat::NodeStatus::HEARTBEAT_CONNECTED) {
      result.push_back(nodeId);
    }
  }
  return result;
}

std::vector<flat::ChainId> GcChainLocator::getLocalHeadChains(const flat::RoutingInfo &routingInfo) const {
  std::vector<flat::ChainId> result;

  // Include unconfigured and historical CR chains so unknown tables remain discoverable.
  auto gcChains = buildGcChainSet(routingInfo);
  if (gcChains.empty()) {
    XLOGF(INFO, "GcChainLocator: no CR chains found in routing info");
    return result;
  }

  // Collect all storage node IDs on the same hostname as this GC worker.
  robin_hood::unordered_set<flat::NodeId> localNodeIds;
  for (auto nodeId : getLocalStorageNodeIds(routingInfo)) {
    localNodeIds.insert(nodeId);
  }

  if (localNodeIds.empty()) {
    XLOGF(WARN, "GcChainLocator: no local storage nodes found on hostname {}", hostname_);
    return result;
  }

  // Iterate routed CR chains whose GC owner is a local node.
  // The GC owner is determined by hashing each UPTODATE target's (targetId, nodeId)
  // and picking the node with the highest hash, giving a uniform and deterministic
  // assignment across all GC workers.
  for (auto chainId : gcChains) {
    auto chainInfo = routingInfo.getChain(chainId);
    if (chainInfo == nullptr || chainInfo->targets.empty()) {
      continue;
    }

    auto ownerNode = getGcOwnerNode(*chainInfo, routingInfo);
    if (ownerNode.has_value() && localNodeIds.count(ownerNode.value()) > 0) {
      result.push_back(chainId);
    }
  }

  return result;
}

bool GcChainLocator::isGcOwnerLocal(flat::ChainId chainId) const {
  auto ri = mgmtdClient_->getRoutingInfo()->raw();
  if (!ri) {
    return false;
  }
  auto chainInfo = ri->getChain(chainId);
  if (chainInfo == nullptr || chainInfo->targets.empty()) {
    return false;
  }
  auto ownerNode = getGcOwnerNode(*chainInfo, *ri);
  if (!ownerNode.has_value()) {
    return false;
  }
  auto nodeInfo = ri->getNode(ownerNode.value());
  if (nodeInfo == nullptr) {
    return false;
  }
  return nodeInfo->app.hostname == hostname_;
}

CoTask<std::vector<gc_worker::GcDiskStatus>> GcChainLocator::computeCapacityLimits(
    const flat::RoutingInfo &routingInfo,
    storage::client::StorageClient &storageClient,
    const robin_hood::unordered_set<flat::ChainId> &localHeadChainSet,
    const robin_hood::unordered_map<flat::ChainId, flat::ChainTableId> &chainToTable,
    const std::map<std::string, double> &chainTableCapacityRatio,
    uint64_t diskCapacityOverride) const {
  std::vector<gc_worker::GcDiskStatus> diskStatuses;
  // Per-target capacity limit, used internally to compute per-chain limits.
  robin_hood::unordered_map<flat::TargetId, uint64_t> targetCapacity;

  // Build EC target set and per-CR-chain EC scaling info from crEcMappings.
  // Capacity formula: disk_capacity / num_cr_targets_on_disk * k * R / (k + m)
  // where k = dataFragments, m = parityFragments, R = numReplicas (mode of target counts).
  struct EcScalingInfo {
    uint32_t k = 0;  // dataFragments
    uint32_t m = 0;  // parityFragments
    uint32_t r = 0;  // numReplicas (mode of target counts in the CR chain table)
  };
  robin_hood::unordered_set<flat::TargetId> ecTargetIds;
  robin_hood::unordered_map<flat::ChainId, EcScalingInfo> crChainEcScaling;
  for (const auto &[_, mapping] : routingInfo.crEcMappings) {
    // Collect EC targets.
    auto ecChainTable = routingInfo.getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
    if (ecChainTable != nullptr) {
      for (auto chainId : ecChainTable->chains) {
        auto chainInfo = routingInfo.getChain(chainId);
        if (chainInfo == nullptr) {
          continue;
        }
        for (const auto &t : chainInfo->targets) {
          ecTargetIds.insert(t.targetId);
        }
      }
    }
    // Map CR chains to their EC scaling info (encoding args + replica count).
    auto crChainTable = routingInfo.getChainTable(mapping.crChainTableId, mapping.crChainTableVersion);
    if (crChainTable != nullptr) {
      // Compute mode (most frequent value) of target counts across all CR chains in this table.
      robin_hood::unordered_map<uint32_t, uint32_t> targetCountFreq;
      for (auto chainId : crChainTable->chains) {
        auto chainInfo = routingInfo.getChain(chainId);
        if (chainInfo != nullptr) {
          targetCountFreq[static_cast<uint32_t>(chainInfo->targets.size())]++;
        }
      }
      uint32_t modeTargetCount = 0;
      uint32_t maxFreq = 0;
      for (const auto &[count, freq] : targetCountFreq) {
        if (freq > maxFreq) {
          maxFreq = freq;
          modeTargetCount = count;
        }
      }

      EcScalingInfo info;
      info.k = mapping.encodingArgs.dataFragments;
      info.m = mapping.encodingArgs.parityFragments;
      info.r = modeTargetCount;
      for (auto chainId : crChainTable->chains) {
        crChainEcScaling[chainId] = info;
      }
    }
  }

  // Build the set of GC-managed chain IDs for filtering targets on each disk.
  auto gcChains = buildGcChainSet(routingInfo);
  // Collect target IDs belonging to GC-managed chains for disk filtering.
  robin_hood::unordered_set<flat::TargetId> gcTargetIds;
  for (auto chainId : gcChains) {
    auto chainInfo = routingInfo.getChain(chainId);
    if (chainInfo != nullptr) {
      for (const auto &t : chainInfo->targets) {
        gcTargetIds.insert(t.targetId);
      }
    }
  }

  // Convert string-keyed ratio map to uint32_t-keyed for fast lookup (once, outside loop).
  robin_hood::unordered_map<uint32_t, double> ratioMap;
  for (const auto &[key, ratio] : chainTableCapacityRatio) {
    try {
      ratioMap[static_cast<uint32_t>(std::stoul(key))] = ratio;
    } catch (const std::exception &) {
      XLOGF(WARN, "GcChainLocator: invalid chain_table_capacity_ratio key '{}', skipping", key);
    }
  }

  // Helper lambda: apply EC scaling to a base per-target capacity.
  auto applyEcScaling = [&](uint64_t baseCapacity, flat::TargetId anyTargetId) -> uint64_t {
    auto targetInfo = routingInfo.getTarget(anyTargetId);
    if (targetInfo != nullptr) {
      auto it = crChainEcScaling.find(targetInfo->chainId);
      if (it != crChainEcScaling.end()) {
        auto k = it->second.k;
        auto m = it->second.m;
        auto r = it->second.r;
        if (k > 0 && k + m > 0 && r > 0) {
          return baseCapacity * k * r / (k + m);
        }
      }
    }
    return baseCapacity;
  };

  auto now = UtcClock::now();
  auto localNodeIds = getLocalStorageNodeIds(routingInfo);
  for (auto nodeId : localNodeIds) {
    auto spaceResult = co_await storageClient.querySpaceInfo(nodeId);
    if (spaceResult.hasError()) {
      XLOGF(WARN, "GcChainLocator: failed to querySpaceInfo for node {}: {}", nodeId, spaceResult.error());
      continue;
    }
    uint32_t diskIndex = 0;
    for (const auto &spaceInfo : spaceResult.value().spaceInfos) {
      gc_worker::GcDiskStatus ds;
      ds.nodeId = nodeId;
      ds.diskIndex = diskIndex;
      ds.diskPath = spaceInfo.path;
      ds.diskCapacity = spaceInfo.capacity;
      ds.diskFree = spaceInfo.free;
      ds.lastUpdateTime = now;

      // Compute EC used size for observability.
      for (auto targetId : spaceInfo.targetIds) {
        if (ecTargetIds.count(targetId) > 0) {
          auto targetInfo = routingInfo.getTarget(targetId);
          if (targetInfo != nullptr) {
            ds.ecTargetUsedSize += targetInfo->usedSize;
          }
        }
      }

      // Collect GC-managed CR targets on this disk and their chain IDs.
      robin_hood::unordered_set<flat::ChainId> crChainIds;
      std::vector<flat::TargetId> crTargetsOnDisk;
      for (auto targetId : spaceInfo.targetIds) {
        if (gcTargetIds.count(targetId) > 0 && ecTargetIds.count(targetId) == 0) {
          crTargetsOnDisk.push_back(targetId);
          auto targetInfo = routingInfo.getTarget(targetId);
          if (targetInfo != nullptr) {
            crChainIds.insert(targetInfo->chainId);
          }
        }
      }

      if (!crTargetsOnDisk.empty()) {
        // Group CR targets by chain table ID.
        robin_hood::unordered_map<uint32_t, std::vector<flat::TargetId>> tableTargets;
        std::vector<flat::TargetId> unlistedTargets;
        for (auto targetId : crTargetsOnDisk) {
          auto targetInfo = routingInfo.getTarget(targetId);
          if (targetInfo == nullptr) {
            continue;
          }
          auto ctIt = chainToTable.find(targetInfo->chainId);
          if (ctIt == chainToTable.end()) {
            unlistedTargets.push_back(targetId);
            continue;
          }
          uint32_t ctIdRaw = ctIt->second.toUnderType();
          if (ratioMap.count(ctIdRaw) > 0) {
            tableTargets[ctIdRaw].push_back(targetId);
          } else {
            unlistedTargets.push_back(targetId);
          }
        }

        // Compute remaining ratio for unlisted chain tables.
        double listedRatioSum = 0.0;
        for (const auto &[ctIdRaw, ratio] : ratioMap) {
          listedRatioSum += ratio;
        }
        double unlistedRatio = std::max(0.0, 1.0 - listedRatioSum);

        uint64_t diskCapacity = spaceInfo.capacity;
        if (diskCapacityOverride > spaceInfo.capacity) {
          XLOGF_EVERY_MS(DFATAL,
                         1000,
                         "GcChainLocator: disk capacity override {} exceeds capacity {} for node {} disk {} ({})",
                         diskCapacityOverride,
                         spaceInfo.capacity,
                         nodeId,
                         diskIndex,
                         spaceInfo.path);
        } else if (diskCapacityOverride > 0) {
          diskCapacity = diskCapacityOverride;
        }

        // Assign capacity to listed chain tables.
        for (auto &[ctIdRaw, targets] : tableTargets) {
          double ratio = ratioMap.at(ctIdRaw);
          uint64_t tableCapacity = static_cast<uint64_t>(diskCapacity * ratio);
          uint64_t perTargetCapacity = tableCapacity / targets.size();
          for (auto targetId : targets) {
            targetCapacity[targetId] = applyEcScaling(perTargetCapacity, targetId);
          }
        }

        // Assign remaining capacity to unlisted chain tables.
        if (!unlistedTargets.empty()) {
          uint64_t remainingCapacity = static_cast<uint64_t>(diskCapacity * unlistedRatio);
          uint64_t perTargetCapacity = remainingCapacity / unlistedTargets.size();
          for (auto targetId : unlistedTargets) {
            targetCapacity[targetId] = applyEcScaling(perTargetCapacity, targetId);
          }
        }
      }

      // Build skeleton GcChainSummary entries with capacity limits.
      ds.totalChains = static_cast<uint32_t>(crChainIds.size());
      for (auto chainId : crChainIds) {
        gc_worker::GcChainSummary summary;
        summary.chainId = chainId;
        summary.isLocalHead = localHeadChainSet.count(chainId) > 0;
        if (summary.isLocalHead) {
          ds.localHeadChains++;
        }
        // Look up per-chain capacity from the first matching target.
        auto chainInfo = routingInfo.getChain(chainId);
        if (chainInfo != nullptr) {
          for (const auto &t : chainInfo->targets) {
            auto capIt = targetCapacity.find(t.targetId);
            if (capIt != targetCapacity.end()) {
              summary.capacityLimit = capIt->second;
              break;
            }
          }
        }
        ds.chains.push_back(std::move(summary));
      }
      std::sort(ds.chains.begin(), ds.chains.end(), [](const auto &a, const auto &b) { return a.chainId < b.chainId; });

      diskStatuses.push_back(std::move(ds));
      ++diskIndex;
    }
  }

  co_return diskStatuses;
}

std::vector<flat::TargetId> GcChainLocator::getServingTargetIds(flat::ChainId chainId) const {
  auto ri = mgmtdClient_->getRoutingInfo()->raw();
  if (!ri) {
    return {};
  }
  auto chainInfo = ri->getChain(chainId);
  if (!chainInfo) {
    return {};
  }
  std::vector<flat::TargetId> result;
  for (const auto &t : chainInfo->targets) {
    if (t.publicState == flat::PublicTargetState::SERVING) {
      result.push_back(t.targetId);
    }
  }
  return result;
}

bool GcChainLocator::isTargetOnSyncingDisk(flat::TargetId targetId) const {
  if (!syncingDiskTracker_) return false;

  auto cachedSet = syncingDiskTracker_->getSyncingDiskSet();
  if (!cachedSet) return false;

  auto ri = mgmtdClient_->getRoutingInfo()->raw();
  if (!ri) return false;

  const auto *targetInfo = ri->getTarget(targetId);
  if (!targetInfo || !targetInfo->nodeId || !targetInfo->diskIndex) return false;

  auto key = (static_cast<uint64_t>(targetInfo->nodeId->toUnderType()) << 32) | *targetInfo->diskIndex;
  return cachedSet->count(key) > 0;
}

}  // namespace hf3fs::gc_worker::server
