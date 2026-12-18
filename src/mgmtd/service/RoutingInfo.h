#pragma once

#include <immer/map.hpp>
#include <memory>

#include "LocalTargetInfoWithNodeId.h"
#include "NodeInfoWrapper.h"
#include "TargetInfo.h"
#include "fbs/mgmtd/ChainInfo.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::core {
struct ServiceOperation;
}

namespace hf3fs::mgmtd {
struct MgmtdConfig;
class MgmtdTargetInfoLoader;

namespace testing {
class MgmtdTestHelper;
}

using NodeMap = robin_hood::unordered_map<flat::NodeId, NodeInfoWrapper>;
using ChainTableVersionMap = std::map<flat::ChainTableVersion, flat::ChainTable>;
using ChainTableMap = robin_hood::unordered_map<flat::ChainTableId, ChainTableVersionMap>;
// chains and targets use immer::map for O(1) copy with structural sharing.
using ChainMap = immer::map<flat::ChainId, flat::ChainInfo>;
using TargetMap = immer::map<flat::TargetId, TargetInfo>;
using CrEcMappingMap = robin_hood::unordered_map<flat::CrEcMappingId, flat::CrEcMappingInfo>;
using NewBornChains = robin_hood::unordered_map<flat::ChainId, SteadyTime>;
using OrphanTargetsByTargetId = robin_hood::unordered_map<flat::TargetId, flat::TargetInfo>;
using OrphanTargetsByNodeId = robin_hood::unordered_map<flat::NodeId, robin_hood::unordered_set<flat::TargetId>>;

struct RoutingInfo {
  RoutingInfo();

  bool routingInfoChanged = false;                  // periodicly promote routingInfoVersion
  flat::RoutingInfoVersion routingInfoVersion{1};   // ensure version 0 is less than any valid version
  ChainTableMap chainTables;                        // persistent (small, not COW)
  CrEcMappingMap crEcMappings;                      // persistent (small, not COW)
  NewBornChains newBornChains;                      // temporal
  OrphanTargetsByTargetId orphanTargetsByTargetId;  // temporal
  OrphanTargetsByNodeId orphanTargetsByNodeId;      // temporal

  // ---- nodeMap: shared_ptr COW (small, ~1000 entries) ----
  const NodeMap &nodeMap() const { return *nodeMap_; }
  NodeMap &mutableNodeMap() {
    cowIfShared(nodeMap_);
    return *nodeMap_;
  }

  // ---- chains/targets: immer::map (structural sharing, O(log N) update) ----
  const ChainMap &chains() const { return chains_; }
  const TargetMap &getTargets() const { return targets_; }

  void applyChainTargetChanges(core::ServiceOperation &ctx, const std::vector<flat::ChainInfo> &changedChains);

  void localUpdateTargets(flat::NodeId nodeId,
                          const std::vector<flat::LocalTargetInfo> &targets,
                          const MgmtdConfig &config);

  void updateChain(flat::ChainId cid, const flat::ChainInfo &chain);
  const flat::ChainInfo &getChain(flat::ChainId cid) const;

  void insertNewChain(const flat::ChainInfo &chain);

  void insertNewTarget(flat::ChainId cid, const flat::ChainTargetInfo &cti);

  void removeTarget(flat::ChainId cid, flat::TargetId tid);

  Result<bool> disableTarget(flat::TargetId tid, UtcTime timestamp);

  template <typename Fn>
  void updateTarget(flat::TargetId tid, Fn &&func) {
    auto *p = targets_.find(tid);
    XLOGF_IF(DFATAL, !p, "tid = {}", tid);
    if (p) {
      auto copy = *p;
      func(copy);
      targets_ = std::move(targets_).set(tid, std::move(copy));
    }
  }

  void setTarget(flat::TargetId tid, TargetInfo ti) { targets_ = std::move(targets_).set(tid, std::move(ti)); }

  void eraseTarget(flat::TargetId tid) { targets_ = std::move(targets_).erase(tid); }

  void eraseChain(flat::ChainId cid) { chains_ = std::move(chains_).erase(cid); }

  void insertNewCrEcMapping(const flat::CrEcMappingInfo &mapping);

  void reset(flat::RoutingInfoVersion routingInfoVersion,
             NodeMap allNodes,
             ChainTableMap allChainTables,
             ChainMap allChains,
             TargetMap allTargets,
             CrEcMappingMap allCrEcMappings);

 private:
  template <typename T>
  static void cowIfShared(std::shared_ptr<T> &ptr) {
    if (ptr.use_count() > 1) {
      ptr = std::make_shared<T>(*ptr);
    }
  }

  void eraseOrphanTarget(flat::TargetId tid);

  std::shared_ptr<NodeMap> nodeMap_;  // COW via shared_ptr (small, ~1000 entries)
  ChainMap chains_;                   // immer::map (structural sharing)
  TargetMap targets_;                 // immer::map (structural sharing)

  friend class testing::MgmtdTestHelper;
};

}  // namespace hf3fs::mgmtd
