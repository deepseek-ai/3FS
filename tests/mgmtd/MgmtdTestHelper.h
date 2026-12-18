#pragma once

#include "common/utils/StringUtils.h"
#include "mgmtd/MgmtdServer.h"
#include "mgmtd/background/MgmtdLeaseExtender.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd::testing {

class MgmtdTestHelper {
 public:
  MgmtdTestHelper(MgmtdOperator &op)
      : op_(op) {}
  MgmtdTestHelper(MgmtdServer &server)
      : MgmtdTestHelper(*server.mgmtdOperator_) {}

  MgmtdState &getState() { return op_.state_; }
  MgmtdStore &getStore() { return op_.state_.store_; }
  kv::IKVEngine &getEngine() { return *op_.state_.env_->kvEngine(); }

  CoTask<NodeInfoWrapper> getNodeInfo(flat::NodeId id) {
    auto dataPtr = op_.state_.loadData();
    const auto &nm = dataPtr->routingInfo.nodeMap();
    assert(nm.contains(id));
    co_return nm.at(id);
  }

  /// Test-only: RCU-update a node's info in-place.
  void updateNodeInfo(flat::NodeId id, std::function<void(NodeInfoWrapper &)> updater) {
    op_.state_.rcuUpdateData([&](MgmtdData &data) {
      auto it = data.routingInfo.mutableNodeMap().find(id);
      assert(it != data.routingInfo.mutableNodeMap().end());
      updater(it->second);
    });
  }

  /// Read lastHeartbeatTs from hot data for a node.
  UtcTime getNodeLastHeartbeatTs(flat::NodeId id) const {
    auto *h = op_.state_.hotData_.findNode(id);
    return h ? h->getLastHeartbeatTs() : UtcTime{};
  }

  CoTask<void> extendLease() { co_await op_.backgroundRunner_.leaseExtender_->extend(); }

  // Single rounds of the other background tasks, for tests that drive them step by step instead of
  // starting the runner. The operator must be built with a background executor.
  CoTask<void> updateChains(SteadyTime &lastUpdateTs);
  CoTask<void> checkHeartbeat();
  CoTask<void> checkNewBornChains();
  CoTask<void> bumpRoutingInfoVersion();
  CoTask<void> persistTargetInfo();
  CoTask<void> loadTargetInfo();

  CoTryTask<void> setRoutingInfo(std::function<void(flat::RoutingInfo &)> callback);

  // `uniformReplicaCount`: every chain of a chain table has the same number of targets. A replacement
  // in progress (UpdateChain REMOVE before ADD) legitimately breaks it.
  // allowEmptyChains: EC resync leaves the backup chain empty after FORCE_REMOVE of its target.
  static Result<Void> checkDataIntegrity(const flat::RoutingInfo &ri,
                                         bool uniformReplicaCount = true,
                                         bool allowEmptyChains = false);

 private:
  MgmtdOperator &op_;
};
}  // namespace hf3fs::mgmtd::testing
