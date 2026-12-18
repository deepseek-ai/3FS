#include "HeartbeatOperation.h"

#include "common/utils/StringUtils.h"
#include "fbs/mgmtd/NodeConversion.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {
flat::NodeInfo onNewNode(const flat::HeartbeatInfo &hb) {
  flat::NodeInfo sn;
  sn.app = hb.app;
  sn.type = hb.type();
  sn.status = flat::NodeStatus::HEARTBEAT_CONNECTED;
  // lastHeartbeatTs is maintained in HotData, not in RCU data.
  // sn.tags is empty
  sn.configVersion = hb.configVersion;
  return sn;
}

flat::NodeInfo onNodeChanged(const flat::NodeInfo &oldNodeInfo, const flat::HeartbeatInfo &hb, UtcTime) {
  flat::NodeInfo sn = oldNodeInfo;
  sn.app = hb.app;
  sn.status = flat::NodeStatus::HEARTBEAT_CONNECTED;
  sn.configVersion = hb.configVersion;
  sn.configStatus = hb.configStatus;
  return sn;
}

Result<flat::NodeInfo> prepareNewNodeInfo(MgmtdState &state,
                                          core::ServiceOperation &ctx,
                                          UtcTime now,
                                          const NodeInfoWrapper *oldNode,
                                          const flat::HeartbeatInfo &hb) {
  auto nodeId = hb.app.nodeId;
  if (!oldNode) {
    if (state.config_.allow_heartbeat_from_unregistered()) {
      XLOG_OP_INFO(ctx, "auto register");
      return onNewNode(hb);
    } else {
      RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kHeartbeatFail, "{} not registered", nodeId);
    }
  }

  const auto &oldNodeBase = oldNode->base();
  if (oldNodeBase.type != hb.type()) {
    RETURN_AND_LOG_OP_ERR(ctx,
                          MgmtdCode::kHeartbeatFail,
                          "{} type mismatch: registered {} got {}",
                          nodeId,
                          magic_enum::enum_name(oldNodeBase.type),
                          magic_enum::enum_name(hb.type()));
  }
  if (oldNodeBase.status == flat::NodeStatus::DISABLED) {
    RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kHeartbeatFail, "{} is marked as DISABLED", nodeId);
  }

  // Opportunistic hbVersion pre-check (relaxed read, not authoritative).
  // The real check is the CAS in tryAdvanceHbVersion() at the call site.
  // This just avoids wasted work (toPersistentNode, localUpdateTargetsIsNoop, etc.)
  // for obviously stale heartbeats.
  if (auto *h = state.hotData_.findNode(nodeId)) {
    if (h->getHbVersion() >= hb.hbVersion) {
      XLOG_OP_WARN(ctx,
                   "{} heartbeat version stale (pre-check): last {} received {}",
                   nodeId,
                   h->getHbVersion(),
                   hb.hbVersion);
      return makeError(MgmtdCode::kHeartbeatVersionStale, fmt::format("{}", h->getHbVersion().toUnderType()));
    }
  }

  return onNodeChanged(oldNodeBase, hb, now);
}

Result<Void> prepareHandleHeartbeat(MgmtdState &state,
                                    core::ServiceOperation &ctx,
                                    const MgmtdData &data,
                                    UtcTime now,
                                    const flat::HeartbeatInfo &hb,
                                    const NodeInfoWrapper **oldNodePtr,
                                    flat::NodeInfo &newNode) {
  auto nodeId = hb.app.nodeId;
  RETURN_ON_ERROR(data.checkConfigVersion(ctx, hb.type(), hb.configVersion));

  const auto &ri = data.routingInfo;
  auto nodeIt = ri.nodeMap().find(nodeId);
  if (nodeIt != ri.nodeMap().end()) {
    *oldNodePtr = &nodeIt->second;
  } else {
    *oldNodePtr = nullptr;
  }

  auto newNodeRes = prepareNewNodeInfo(state, ctx, now, *oldNodePtr, hb);
  RETURN_ON_ERROR(newNodeRes);
  newNode = *newNodeRes;

  if (hb.type() == flat::NodeType::STORAGE) {
    const auto &shb = hb.asStorage();
    robin_hood::unordered_set<flat::TargetId> seenTargets;
    seenTargets.reserve(shb.targets.size());
    for (const auto &lti : shb.targets) {
      if (!seenTargets.insert(lti.targetId).second) {
        RETURN_AND_LOG_OP_ERR(ctx,
                              MgmtdCode::kHeartbeatFail,
                              "Duplicated target id in HeartbeatInfo: {}",
                              lti.targetId);
      }
      using LS = flat::LocalTargetState;
      switch (lti.localState) {
        case LS::INVALID:
          RETURN_AND_LOG_OP_ERR(ctx,
                                MgmtdCode::kHeartbeatFail,
                                "Invalid LocalTargetState {} for {}",
                                toString(lti.localState),
                                lti.targetId);
        case LS::OFFLINE:
        case LS::ONLINE:
        case LS::UPTODATE:
          // valid LocalTargetState
          break;
      }
    }
  }

  return Void{};
}
}  // namespace

// Check whether localUpdateTargets would modify any cold (RCU) fields.
// Returns true if all targets are known and none have changed localState, nodeId,
// diskIndex, chainId, or disabledTimestamp — meaning the RCU data needs no update.
bool localUpdateTargetsIsNoop(const RoutingInfo &ri,
                              flat::NodeId nodeId,
                              const std::vector<flat::LocalTargetInfo> &targets,
                              const MgmtdConfig &config) {
  for (const auto &lti : targets) {
    auto *p = ri.getTargets().find(lti.targetId);
    if (!p) {
      return false;  // orphan target → needs RCU write
    }
    const auto &base = p->base();

    // Check shouldIgnore logic
    bool shouldIgnore = [&] {
      if (lti.chainVersion == 0 || !config.heartbeat_ignore_stale_targets()) return false;
      auto chainId = lti.chainId != flat::ChainId{} ? lti.chainId : base.chainId;
      auto *chainPtr = ri.chains().find(chainId);
      if (!chainPtr) return true;
      return chainPtr->chainVersion > lti.chainVersion;
    }();
    if (shouldIgnore) continue;

    if (base.localState != lti.localState) return false;
    if (base.nodeId != nodeId) return false;
    if (base.diskIndex != lti.diskIndex) return false;
    if (lti.chainId != flat::ChainId{} && lti.chainId != base.chainId) return false;
    if (base.disabledTimestamp < lti.disabledTimestamp) return false;
  }
  return true;
}

CoTryTask<HeartbeatRsp> HeartbeatOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));

  const auto &hb = req.info;
  auto timestamp = req.timestamp;
  auto nodeId = hb.app.nodeId;

  auto handler = [&]() -> CoTryTask<HeartbeatRsp> {
    if (nodeId == state.selfId()) {
      CO_RETURN_AND_LOG_OP_ERR(*this, MgmtdCode::kHeartbeatFail, "Node id {} duplicated", nodeId);
    }
    if (nodeId == 0) {
      CO_RETURN_AND_LOG_OP_ERR(*this, MgmtdCode::kHeartbeatFail, "Node id is 0");
    }

    auto now = state.utcNow();
    const auto validWindow = state.config_.heartbeat_timestamp_valid_window().asUs();
    if (validWindow.count() != 0 && (timestamp + validWindow < now || now + validWindow < timestamp)) {
      CO_RETURN_AND_LOG_OP_ERR(*this,
                               MgmtdCode::kHeartbeatFail,
                               "Too much timestamp deviation. now {} timestamp {}",
                               now.toMicroseconds(),
                               timestamp.toMicroseconds());
    }

    // ---- Lock-free fast path ----
    // Most heartbeats only update hot data (timestamps, usedSize, hbVersion).
    // We can skip writerMu_ and rcuUpdateData entirely when:
    //   1. Node is already registered
    //   2. No persistent info changed (hostname, tags, serviceGroups, etc.)
    //   3. Status didn't change (still CONNECTED)
    //   4. localUpdateTargets would be a no-op on RCU data
    {
      auto dataPtr = state.loadData();

      const NodeInfoWrapper *oldNode = nullptr;
      flat::NodeInfo newNode;
      auto prepareRes = prepareHandleHeartbeat(state, *this, *dataPtr, now, hb, &oldNode, newNode);
      if (prepareRes.hasError()) {
        co_return makeError(std::move(prepareRes).error());
      }

      auto persistentNewNode = flat::toPersistentNode(newNode);
      bool needPersist = oldNode == nullptr || flat::toPersistentNode(oldNode->base()) != persistentNewNode;
      bool statusChanged = oldNode == nullptr || oldNode->base().status != newNode.status;

      // Check if any non-hot NodeInfo fields changed (configVersion, configStatus, app, etc.)
      // Compare newNode against oldNode->base(), ignoring lastHeartbeatTs (which is hot).
      bool nodeInfoChanged = false;
      if (oldNode != nullptr) {
        const auto &old = oldNode->base();
        nodeInfoChanged = old.app != newNode.app || old.configVersion != newNode.configVersion ||
                          old.configStatus != newNode.configStatus;
      }

      bool targetNoop = true;
      if (hb.type() == flat::NodeType::STORAGE) {
        targetNoop = localUpdateTargetsIsNoop(dataPtr->routingInfo, nodeId, hb.asStorage().targets, state.config_);
      }

      if (!needPersist && !statusChanged && !nodeInfoChanged && targetNoop) {
        // Fast path: only update hot data, no RCU copy needed.
        // Atomically advance hbVersion via CAS to prevent stale/duplicate heartbeats.
        auto &nodeHot = state.hotData_.getOrCreateNode(nodeId);
        if (!nodeHot.tryAdvanceHbVersion(hb.hbVersion)) {
          // NOTE: clients parse the leading integer of the message as the server-side
          // version (scn::scan in MgmtdClient/MgmtdHeartbeater), so it must contain
          // only the numeric value.
          XLOG_OP_WARN(*this,
                       "{} heartbeat version stale: last {} received {}",
                       nodeId,
                       nodeHot.getHbVersion(),
                       hb.hbVersion);
          co_return makeError(MgmtdCode::kHeartbeatVersionStale,
                              fmt::format("{}", nodeHot.getHbVersion().toUnderType()));
        }

        auto steadyNow = SteadyClock::now();
        nodeHot.setLastHeartbeatTs(now);
        nodeHot.setSteadyTs(steadyNow);

        if (hb.type() == flat::NodeType::STORAGE) {
          for (const auto &lti : hb.asStorage().targets) {
            auto &targetHot = state.hotData_.getOrCreateTarget(lti.targetId);
            targetHot.setUsedSize(lti.usedSize);
            targetHot.setSteadyTs(steadyNow);
          }
        }

        HeartbeatRsp rsp;
        rsp.config = dataPtr->getConfig(hb.type(), hb.configVersion, /*latest=*/true);
        co_return rsp;
      }
    }

    // ---- Slow path: needs writerMu_ + rcuUpdateData ----
    auto writerLock = co_await state.coScopedLock<"Heartbeat">();

    // Re-validate under lock (state may have changed since fast-path check).
    const NodeInfoWrapper *oldNode = nullptr;
    flat::NodeInfo newNode;
    auto dataPtr = state.loadData();
    CO_RETURN_ON_ERROR(prepareHandleHeartbeat(state, *this, *dataPtr, now, hb, &oldNode, newNode));

    // Atomically advance hbVersion via CAS — must happen BEFORE FDB write
    // to avoid persisting stale data that CAS would reject.
    auto &nodeHot = state.hotData_.getOrCreateNode(nodeId);
    if (!nodeHot.tryAdvanceHbVersion(hb.hbVersion)) {
      // NOTE: message must contain only the numeric server-side version (see fast path).
      XLOG_OP_WARN(*this,
                   "{} heartbeat version stale: last {} received {}",
                   nodeId,
                   nodeHot.getHbVersion(),
                   hb.hbVersion);
      co_return makeError(MgmtdCode::kHeartbeatVersionStale, fmt::format("{}", nodeHot.getHbVersion().toUnderType()));
    }

    auto persistentNewNode = flat::toPersistentNode(newNode);
    auto needPersist = oldNode == nullptr || flat::toPersistentNode(oldNode->base()) != persistentNewNode;
    auto statusChanged = oldNode == nullptr || oldNode->base().status != newNode.status;

    if (needPersist) {
      CO_RETURN_ON_ERROR(
          co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
            co_return co_await state.store_.storeNodeInfo(txn, persistentNewNode);
          }));
    }

    if (statusChanged) {
      XLOG_OP_INFO(*this,
                   "ReceiveHeartbeat {} node {} status changed to {}",
                   magic_enum::enum_name(newNode.type),
                   newNode.app.nodeId,
                   magic_enum::enum_name(newNode.status));
    }

    {
      HeartbeatRsp rsp;

      auto steadyNow = SteadyClock::now();
      nodeHot.setLastHeartbeatTs(now);
      nodeHot.setSteadyTs(steadyNow);

      if (hb.type() == flat::NodeType::STORAGE) {
        for (const auto &lti : hb.asStorage().targets) {
          auto &targetHot = state.hotData_.getOrCreateTarget(lti.targetId);
          targetHot.setUsedSize(lti.usedSize);
          targetHot.setSteadyTs(steadyNow);
        }
      }

      state.rcuUpdateData([&](MgmtdData &data) {
        auto &ri = data.routingInfo;
        ri.routingInfoChanged |= statusChanged;

        auto &info = ri.mutableNodeMap()[nodeId];
        info.base() = newNode;

        if (hb.type() == flat::NodeType::STORAGE) {
          data.routingInfo.localUpdateTargets(nodeId, hb.asStorage().targets, state.config_);
        }

        if (needPersist) {
          updateMemoryRoutingInfo(ri, *this);
        }

        if (statusChanged) {
          info.recordStatusChange(newNode.status, now);
        }

        rsp.config = data.getConfig(hb.type(), hb.configVersion, /*latest=*/true);
      });
      co_return rsp;
    }
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd
