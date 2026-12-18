#pragma once

#include <folly/Synchronized.h>

#include "ClientSession.h"
#include "RoutingInfo.h"
#include "common/utils/RobinHoodUtils.h"
#include "fbs/mgmtd/ConfigInfo.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::core {
struct ServiceOperation;
}

namespace hf3fs::mgmtd {
using VersionedConfigMap = std::map<flat::ConfigVersion, flat::ConfigInfo>;
using ConfigMap = std::map<flat::NodeType, VersionedConfigMap>;
using UniversalTagsMap = RHStringHashMap<std::vector<flat::TagPair>>;

struct HotData;
struct MgmtdConfig;

/// Caches for built flat::RoutingInfo responses. Lives outside MgmtdData (on MgmtdState)
/// to avoid being deep-copied on every rcuUpdateData().
struct RoutingInfoCaches {
  folly::Synchronized<std::shared_ptr<const flat::RoutingInfo>> routingInfoCache;
};

struct MgmtdData {
  SteadyTime leaseStartTs;
  // leaseStart of the lease this data was loaded under. Primary writes are fenced on it, so a write
  // computed from this data can never commit under a later lease of the same node.
  UtcTime leaseStart;
  RoutingInfo routingInfo;
  ConfigMap configMap;
  UniversalTagsMap universalTagsMap;

  Result<Void> checkConfigVersion(core::ServiceOperation &ctx, flat::NodeType, flat::ConfigVersion version) const;
  std::optional<flat::ConfigInfo> getConfig(flat::NodeType, flat::ConfigVersion version, bool latest) const;
  flat::ConfigVersion getLatestConfigVersion(flat::NodeType) const;

  Result<Void> checkRoutingInfoVersion(core::ServiceOperation &ctx, flat::RoutingInfoVersion version) const;
  std::shared_ptr<const flat::RoutingInfo> getRoutingInfo(flat::RoutingInfoVersion version,
                                                          const MgmtdConfig &config,
                                                          RoutingInfoCaches &caches,
                                                          const HotData *hotData = nullptr) const;

  void appendChangedChains(flat::ChainId chainId,
                           std::vector<flat::ChainInfo> &changedChains,
                           bool tryAdjustTargetOrder) const;

  void reset(UtcTime leaseStart,
             flat::RoutingInfoVersion routingInfoVersion,
             NodeMap allNodes,
             ConfigMap allConfigs,
             ChainTableMap allChainTables,
             ChainMap allChains,
             TargetMap allTargets,
             UniversalTagsMap allUniversalTags,
             CrEcMappingMap allCrEcMappings);

  bool bootstrapping(const MgmtdConfig &config) const;
};

}  // namespace hf3fs::mgmtd
