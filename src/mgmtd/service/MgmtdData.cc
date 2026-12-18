#include "MgmtdData.h"

#include "HotData.h"
#include "MgmtdConfig.h"
#include "common/serde/Serde.h"
#include "core/utils/ServiceOperation.h"
#include "helpers.h"
#include "updateChain.h"

namespace hf3fs::mgmtd {
Result<Void> MgmtdData::checkConfigVersion(core::ServiceOperation &ctx,
                                           flat::NodeType type,
                                           flat::ConfigVersion version) const {
  const auto &cm = configMap;
  auto it = cm.find(type);
  if (it == cm.end()) {
    RETURN_AND_LOG_OP_ERR(ctx, StatusCode::kInvalidArg, "unknown NodeType {}", static_cast<int>(type));
  }
  const auto &versionedMap = it->second;
  if (versionedMap.empty()) {
    RETURN_AND_LOG_OP_ERR(ctx, StatusCode::kInvalidArg, "empty config table for NodeType {}", static_cast<int>(type));
  }
  auto vit = versionedMap.rbegin();
  if (version > vit->first) {
    RETURN_AND_LOG_OP_ERR(ctx,
                          MgmtdCode::kInvalidConfigVersion,
                          "ConfigVersion {} of {} is newer than server's {}",
                          version,
                          magic_enum::enum_name(type),
                          vit->first);
  }
  return Void{};
}

std::optional<flat::ConfigInfo> MgmtdData::getConfig(flat::NodeType type,
                                                     flat::ConfigVersion version,
                                                     bool latest) const {
  const auto &cm = configMap;
  auto it = cm.find(type);
  if (it == cm.end()) {
    XLOGF(ERR, "config table not found for NodeType {}", static_cast<int>(type));
    return std::nullopt;
  }
  const auto &versionedMap = it->second;
  if (versionedMap.empty()) {
    XLOGF(ERR, "config table is empty for NodeType {}", static_cast<int>(type));
    return std::nullopt;
  }
  if (latest) {
    auto vit = versionedMap.rbegin();
    const auto &info = vit->second;
    XLOGF_IF(FATAL,
             version > info.configVersion,
             "Should checked that version from user ({}) not larger than from server ({})",
             version.toUnderType(),
             info.configVersion.toUnderType());
    if (version < info.configVersion) {
      return info;
    } else {
      return std::nullopt;
    }
  } else {
    auto vit = versionedMap.find(version);
    if (vit == versionedMap.end()) {
      return std::nullopt;
    } else {
      return vit->second;
    }
  }
}

flat::ConfigVersion MgmtdData::getLatestConfigVersion(flat::NodeType type) const {
  auto it = configMap.find(type);
  assert(it != configMap.end());
  const auto &versionedMap = it->second;
  assert(!versionedMap.empty());
  return versionedMap.rbegin()->first;
}

Result<Void> MgmtdData::checkRoutingInfoVersion(core::ServiceOperation &ctx, flat::RoutingInfoVersion version) const {
  const auto &info = routingInfo;
  if (version > info.routingInfoVersion) {
    RETURN_AND_LOG_OP_ERR(ctx,
                          MgmtdCode::kInvalidRoutingInfoVersion,
                          "RoutingInfoVersion {} is newer than server's ({})",
                          version,
                          info.routingInfoVersion);
  }
  return Void{};
}

std::shared_ptr<const flat::RoutingInfo> MgmtdData::getRoutingInfo(flat::RoutingInfoVersion version,
                                                                   const MgmtdConfig &config,
                                                                   RoutingInfoCaches &caches,
                                                                   const HotData *hotData) const {
  const auto &info = routingInfo;
  assert(version <= info.routingInfoVersion);
  if (version == info.routingInfoVersion) {
    return nullptr;
  }
  bool enableRoutingInfoCache = config.enable_routinginfo_cache();
  if (enableRoutingInfoCache) {
    auto cachePtr = caches.routingInfoCache.rlock();
    if (*cachePtr && (*cachePtr)->routingInfoVersion == info.routingInfoVersion) {
      // version != 0: the client gave a concrete older version, the latest cached copy is always a
      // valid (newer) answer. version == 0 is a force refresh: only serve from cache while the cached
      // copy is fresh enough, to bound staleness of the baked-in hot fields. max age 0 disables it.
      if (version != 0) {
        return *cachePtr;
      }
      auto maxAge = config.force_refresh_routinginfo_cache_max_age();
      if (maxAge.count() > 0 && RelativeTime::now() - (*cachePtr)->cacheBuiltAt <= maxAge) {
        return *cachePtr;
      }
    }
  }
  // Build a new RoutingInfo into a shared_ptr (single allocation, no extra copies).
  auto res = std::make_shared<flat::RoutingInfo>();
  res->routingInfoVersion = info.routingInfoVersion;
  res->bootstrapping = bootstrapping(config);
  for (const auto &[id, nw] : info.nodeMap()) {
    auto &node = res->nodes[id];
    node = nw.base();
    if (hotData) {
      if (auto *h = hotData->findNode(id)) {
        node.lastHeartbeatTs = h->getLastHeartbeatTs();
      }
    }
  }
  res->chainTables = info.chainTables;
  for (const auto &[k, v] : info.chains()) {
    res->chains[k] = v;
  }
  for (const auto &[k, v] : info.getTargets()) {
    auto &ti = res->targets[k];
    ti = v.base();
    if (hotData) {
      if (auto *h = hotData->findTarget(k)) {
        ti.usedSize = h->getUsedSize();
      }
    }
  }
  res->crEcMappings = info.crEcMappings;
  if (enableRoutingInfoCache) {
    // always try to update cache even for a force refresh since the result is reusable to other requests
    auto cachePtr = caches.routingInfoCache.wlock();
    if (!*cachePtr || (*cachePtr)->routingInfoVersion <= info.routingInfoVersion) {
      *cachePtr = res;
    }
  }
  return res;
}

void MgmtdData::appendChangedChains(flat::ChainId chainId,
                                    std::vector<flat::ChainInfo> &changedChains,
                                    bool tryAdjustTargetOrder) const {
  if (routingInfo.newBornChains.contains(chainId)) return;
  if (!routingInfo.chains().count(chainId)) return;

  const auto &oldChain = routingInfo.getChain(chainId);

  std::vector<ChainTargetInfoEx> oldTargets;
  for (const auto &cti : oldChain.targets) {
    oldTargets.emplace_back(cti, routingInfo.getTargets().at(cti.targetId).base().localState);
  }

  auto newTargets = generateNewChain(oldTargets);
  if (tryAdjustTargetOrder && !oldChain.preferredTargetOrder.empty() &&
      newTargets.back().publicState == flat::PublicTargetState::SERVING) {
    newTargets = rotateAsPreferredOrder(newTargets, oldChain.preferredTargetOrder);
  }
  if (oldTargets != newTargets) {
    flat::ChainInfo newChain;
    newChain.chainId = chainId;
    newChain.chainVersion = nextVersion(oldChain.chainVersion);
    newChain.preferredTargetOrder = oldChain.preferredTargetOrder;
    for (const auto &ti : newTargets) {
      newChain.targets.push_back(ti);
    }
    XLOGF(WARN, "append changed chain {}", serde::toJsonString(newChain));
    changedChains.push_back(std::move(newChain));
  }
}

void MgmtdData::reset(UtcTime leaseStart,
                      flat::RoutingInfoVersion routingInfoVersion,
                      NodeMap allNodes,
                      ConfigMap allConfigs,
                      ChainTableMap allChainTables,
                      ChainMap allChains,
                      TargetMap allTargets,
                      UniversalTagsMap allUniversalTags,
                      CrEcMappingMap allCrEcMappings) {
  routingInfo.reset(routingInfoVersion,
                    std::move(allNodes),
                    std::move(allChainTables),
                    std::move(allChains),
                    std::move(allTargets),
                    std::move(allCrEcMappings));

  configMap = std::move(allConfigs);
  leaseStartTs = SteadyClock::now();
  this->leaseStart = leaseStart;
  universalTagsMap = std::move(allUniversalTags);
}

bool MgmtdData::bootstrapping(const MgmtdConfig &config) const {
  return leaseStartTs + config.bootstrapping_length().asUs() > SteadyClock::now();
}
}  // namespace hf3fs::mgmtd
