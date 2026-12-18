#include "MgmtdMetricsUpdater.h"

#include "common/utils/StringUtils.h"
#include "core/utils/ServiceOperation.h"
#include "core/utils/runOp.h"
#include "mgmtd/service/MgmtdState.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {
template <NameWrapper MetricName, typename Map>
void recordCount(const Map &counts, auto &&instanceF, auto &&tagF) {
  using Key = typename Map::key_type;
  static std::map<Key, monitor::ValueRecorder> recorders;
  auto func = [&](auto &&f, const Key &k) {
    if constexpr (is_specialization<Key, std::tuple>) {
      return std::apply(f, k);
    } else {
      return f(k);
    }
  };
  for (const auto &[k, v] : counts) {
    auto it = recorders.find(k);
    if (it == recorders.end()) {
      auto instance = func(std::forward<decltype(instanceF)>(instanceF), k);
      auto tag = func(std::forward<decltype(tagF)>(tagF), k);
      std::optional<monitor::TagSet> tagSet;
      if (!instance.empty() || !tag.empty()) {
        tagSet = monitor::TagSet();
        if (!instance.empty()) tagSet->addTag(monitor::TagKey::kInstance, instance);
        if (!tag.empty()) tagSet->addTag(monitor::TagKey::kTag, tag);
      }
      it = recorders.try_emplace(k, String(MetricName), std::move(tagSet)).first;
    }
    it->second.set(v);
  }
}

auto emptyString = [](auto &&...) -> String { return ""; };

// Snapshot of aggregated metrics data, collected under lock and reported outside lock.
struct MetricsSnapshot {
  // reportNodeStatus
  std::map<std::tuple<flat::NodeType, flat::NodeStatus>, int64_t> nodeStatusCounts;
  std::map<std::tuple<flat::NodeType, flat::NodeId>, int64_t> nodeStatuses;

  // reportConfigStatus
  std::map<std::tuple<flat::NodeType, ConfigStatus>, int64_t> configStatusCounts;

  // reportChainByReplicaCountStatus
  std::map<size_t, int64_t> chainByReplicaCounts;

  // reportChainTargetCount
  size_t chainCount = 0;
  size_t targetCount = 0;

  // reportTargetCount
  std::map<std::tuple<flat::PublicTargetState, flat::LocalTargetState>, int64_t> targetStatusCounts;
  std::map<std::tuple<flat::ChainId, flat::TargetId>, int64_t> abnormalChains;

  // reportRoutingInfoVersion
  flat::RoutingInfoVersion routingInfoVersion;

  // reportConfigVersions
  std::map<flat::NodeType, int64_t> configVersions;

  // reportLeaseLasting
  SteadyTime leaseStartTs;

  // reportReleaseVersionStatus
  std::map<std::tuple<flat::NodeType, flat::ReleaseVersion>, int64_t> releaseVersionCounts;

  // reportChainStatus
  std::map<std::tuple<size_t, String>, int64_t> chainStatusCounts;

  // reportOrphanTargets
  std::map<flat::NodeId, int64_t> orphanTargetCounts;
};

struct Op : core::ServiceOperationWithMetric<"MgmtdService", "UpdateMetrics", "bg"> {
  String toStringImpl() const final { return "UpdateMetrics"; }

  auto handle(MgmtdState &state) -> CoTryTask<void> {
    // Collect all metrics data under lock into a snapshot, then release the lock.
    MetricsSnapshot snap;
    {
      auto dataPtr = state.loadData();

      auto bootstrapping = dataPtr->leaseStartTs + state.config_.bootstrapping_length() > SteadyClock::now();

      collectNodeStatus(*dataPtr, snap);
      collectConfigStatus(*dataPtr, snap);
      collectChainByReplicaCountStatus(*dataPtr, snap);
      collectChainTargetCount(*dataPtr, snap);
      collectTargetCount(*dataPtr, bootstrapping, snap);
      collectRoutingInfoVersion(*dataPtr, snap);
      collectConfigVersions(*dataPtr, snap);
      collectLeaseLasting(*dataPtr, snap);
      collectReleaseVersionStatus(*dataPtr, snap);
      for (size_t shard = 0; shard < ShardedClientSessionMap::kShardCount; ++shard) {
        auto clientSessionMap = co_await state.clientSessionMap_.coSharedLockShard<"UpdateMetrics">(shard);
        collectClientConfigStatus(*dataPtr, *clientSessionMap, snap);
        collectClientReleaseVersionStatus(*clientSessionMap, snap);
      }
      collectChainStatus(*dataPtr, snap);
      collectOrphanTargets(*dataPtr, snap);
    }

    // Report all metrics outside the lock.
    reportNodeStatus(snap);
    reportConfigStatus(snap);
    reportChainByReplicaCountStatus(snap);
    reportChainTargetCount(snap);
    reportTargetCount(snap);
    reportRoutingInfoVersion(snap);
    reportConfigVersions(snap);
    reportLeaseLasting(snap);
    reportReleaseVersionStatus(snap);
    reportChainStatus(snap);
    reportOrphanTargets(snap);

    co_return Void{};
  }

  // --- Collect functions: run under lock, populate snapshot ---

  static void collectNodeStatus(const MgmtdData &data, MetricsSnapshot &snap) {
    for (const auto &[_, ni] : data.routingInfo.nodeMap()) {
      auto &base = ni.base();
      ++snap.nodeStatusCounts[std::make_tuple(base.type, base.status)];
      snap.nodeStatuses[std::make_tuple(base.type, base.app.nodeId)] =
          static_cast<int64_t>(base.status) + 1;  // because PRIMARY_MGMTD = 0
    }
  }

  static void collectConfigStatus(const MgmtdData &data, MetricsSnapshot &snap) {
    auto add = [&](auto type, auto version, auto status) {
      if (version == 0) {
        status = ConfigStatus::UNKNOWN;
      } else {
        auto latestVersion = data.getLatestConfigVersion(type);
        assert(version <= latestVersion);
        if (version != latestVersion) {
          status = ConfigStatus::STALE;
        }
      }
      ++snap.configStatusCounts[std::make_tuple(type, status)];
    };
    for (const auto &[_, ni] : data.routingInfo.nodeMap()) {
      auto &base = ni.base();
      add(base.type, base.configVersion, base.configStatus);
    }
  }

  static void collectClientConfigStatus(const MgmtdData &data,
                                        const ClientSessionMap &clientSessionMap,
                                        MetricsSnapshot &snap) {
    auto add = [&](auto type, auto version, auto status) {
      if (version == 0) {
        status = ConfigStatus::UNKNOWN;
      } else {
        auto latestVersion = data.getLatestConfigVersion(type);
        assert(version <= latestVersion);
        if (version != latestVersion) {
          status = ConfigStatus::STALE;
        }
      }
      ++snap.configStatusCounts[std::make_tuple(type, status)];
    };
    for (const auto &[_, cs] : clientSessionMap) {
      auto &base = cs.base();
      add(base.type, base.configVersion, base.configStatus);
    }
  }

  static void collectChainByReplicaCountStatus(const MgmtdData &data, MetricsSnapshot &snap) {
    for (const auto &[_, ci] : data.routingInfo.chains()) {
      ++snap.chainByReplicaCounts[ci.targets.size()];
    }
  }

  static void collectChainTargetCount(const MgmtdData &data, MetricsSnapshot &snap) {
    snap.chainCount = data.routingInfo.chains().size();
    snap.targetCount = data.routingInfo.getTargets().size();
  }

  static void collectTargetCount(const MgmtdData &data, bool bootstrapping, MetricsSnapshot &snap) {
    using PS = flat::PublicTargetState;
    for (const auto &[cid, ci] : data.routingInfo.chains()) {
      bool abnormal = false;
      for (const auto &[tid, _] : ci.targets) {
        const auto &ti = data.routingInfo.getTargets().at(tid);
        auto ps = ti.base().publicState;
        auto ls = ti.base().localState;
        ++snap.targetStatusCounts[std::make_tuple(ps, ls)];
        abnormal |= (!bootstrapping && ps != PS::SERVING);
      }
      if (abnormal) {
        for (const auto &cti : ci.targets) {
          snap.abnormalChains[std::make_tuple(cid, cti.targetId)] = static_cast<int64_t>(cti.publicState);
        }
      }
    }
  }

  static void collectRoutingInfoVersion(const MgmtdData &data, MetricsSnapshot &snap) {
    snap.routingInfoVersion = data.routingInfo.routingInfoVersion;
  }

  static void collectConfigVersions(const MgmtdData &data, MetricsSnapshot &snap) {
    for (const auto &[k, vm] : data.configMap) {
      snap.configVersions[k] = vm.rbegin()->first;
    }
  }

  static void collectLeaseLasting(const MgmtdData &data, MetricsSnapshot &snap) {
    snap.leaseStartTs = data.leaseStartTs;
  }

  static void collectReleaseVersionStatus(const MgmtdData &data, MetricsSnapshot &snap) {
    constexpr auto invalidType = static_cast<flat::NodeType>(255U);
    auto activeNode = flat::selectActiveNode();
    for (const auto &[_, ni] : data.routingInfo.nodeMap()) {
      if (!activeNode(ni.base())) continue;
      ++snap.releaseVersionCounts[std::make_tuple(ni.base().type, ni.base().app.releaseVersion)];
      ++snap.releaseVersionCounts[std::make_tuple(invalidType, ni.base().app.releaseVersion)];
    }
  }

  static void collectClientReleaseVersionStatus(const ClientSessionMap &clientSessionMap, MetricsSnapshot &snap) {
    for (const auto &[_, cs] : clientSessionMap) {
      ++snap.releaseVersionCounts[std::make_tuple(cs.base().type, cs.base().releaseVersion)];
    }
  }

  static void collectChainStatus(const MgmtdData &data, MetricsSnapshot &snap) {
    using PS = flat::PublicTargetState;
    for (const auto &[_, ci] : data.routingInfo.chains()) {
      auto replicaCount = ci.targets.size();
      size_t serving = 0, syncing = 0;
      for (const auto &ti : ci.targets) {
        switch (ti.publicState) {
          case PS::SERVING:
            ++serving;
            break;
          case PS::SYNCING:
            ++syncing;
            break;
          default:
            break;
        }
      }
      String status = [&] {
        if (serving == replicaCount)
          return "SERVING-FULL";
        else if (serving)
          return "SERVING-PARTIAL";
        else if (syncing)
          return "SYNCING";
        else
          return "UNAVAILABLE";
      }();
      ++snap.chainStatusCounts[std::make_tuple(replicaCount, status)];
    }
  }

  static void collectOrphanTargets(const MgmtdData &data, MetricsSnapshot &snap) {
    static constexpr auto invalidNodeId = flat::NodeId(0);
    for (const auto &[tid, ti] : data.routingInfo.orphanTargetsByTargetId) {
      XLOGF_IF(FATAL, !ti.nodeId, "Orphan targets should always have nodeId. ti: {}", serde::toJsonString(ti));
      auto nodeId = *ti.nodeId;
      ++snap.orphanTargetCounts[nodeId];
      ++snap.orphanTargetCounts[invalidNodeId];
    }
  }

  // --- Report functions: run outside lock, use snapshot data ---

  static void reportNodeStatus(const MetricsSnapshot &snap) {
    recordCount<"MgmtdService.NodeStatusCount">(
        snap.nodeStatusCounts,
        [](auto type, auto) { return hf3fs::toString(type); },
        [](auto, auto status) { return hf3fs::toString(status); });

    recordCount<"MgmtdService.NodeStatus">(
        snap.nodeStatuses,
        [](auto type, auto id) { return fmt::format("{}_{}", toStringView(type), id.toUnderType()); },
        emptyString);
  }

  static void reportConfigStatus(const MetricsSnapshot &snap) {
    recordCount<"MgmtdService.ConfigStatusCount">(
        snap.configStatusCounts,
        [](auto type, auto) { return hf3fs::toString(type); },
        [](auto, auto status) { return hf3fs::toString(status); });
  }

  static void reportChainByReplicaCountStatus(const MetricsSnapshot &snap) {
    recordCount<"MgmtdService.ChainCountByReplica">(
        snap.chainByReplicaCounts,
        [](auto count) { return std::to_string(count); },
        emptyString);
  }

  static void reportChainTargetCount(const MetricsSnapshot &snap) {
    static monitor::ValueRecorder chainCount("MgmtdService.ChainCount");
    static monitor::ValueRecorder targetCount("MgmtdService.TargetCount");
    chainCount.set(snap.chainCount);
    targetCount.set(snap.targetCount);
  }

  static void reportTargetCount(const MetricsSnapshot &snap) {
    recordCount<"MgmtdService.TargetStatusCount">(
        snap.targetStatusCounts,
        [](auto ps, auto) { return hf3fs::toString(ps); },
        [](auto, auto ls) { return hf3fs::toString(ls); });

    recordCount<"MgmtdService.AbnormalChainStatus">(
        snap.abnormalChains,
        [](auto cid, auto) { return std::to_string(cid); },
        [](auto, auto tid) { return std::to_string(tid); });
  }

  static void reportRoutingInfoVersion(const MetricsSnapshot &snap) {
    static monitor::ValueRecorder recorder("MgmtdService.RoutingInfoVersion");
    recorder.set(snap.routingInfoVersion);
  }

  static void reportConfigVersions(const MetricsSnapshot &snap) {
    recordCount<"MgmtdService.ConfigVersions">(
        snap.configVersions,
        [](auto type) { return hf3fs::toString(type); },
        emptyString);
  }

  static void reportLeaseLasting(const MetricsSnapshot &snap) {
    static monitor::ValueRecorder recorder("MgmtdService.LeaseLasting");
    auto lasting = Duration(SteadyClock::now() - snap.leaseStartTs);
    recorder.set(lasting.count());
  }

  static void reportReleaseVersionStatus(const MetricsSnapshot &snap) {
    constexpr auto invalidType = static_cast<flat::NodeType>(255U);
    recordCount<"MgmtdService.ReleaseVersionCount">(
        snap.releaseVersionCounts,
        [](auto type, auto) { return type == invalidType ? "SERVER" : hf3fs::toString(type); },
        [](auto, auto rv) { return fmt::format("{}", rv); });
  }

  static void reportChainStatus(const MetricsSnapshot &snap) {
    recordCount<"MgmtdService.ChainStatus">(
        snap.chainStatusCounts,
        [](auto replicaCount, auto) { return std::to_string(replicaCount); },
        [](auto, auto status) { return status; });
  }

  static void reportOrphanTargets(const MetricsSnapshot &snap) {
    static constexpr auto invalidNodeId = flat::NodeId(0);
    recordCount<"MgmtdService.OrphanTargetCount">(
        snap.orphanTargetCounts,
        [](auto nodeId) { return nodeId == invalidNodeId ? "" : std::to_string(nodeId); },
        emptyString);
  }
};
}  // namespace

MgmtdMetricsUpdater::MgmtdMetricsUpdater(MgmtdState &state)
    : state_(state) {}

CoTask<void> MgmtdMetricsUpdater::update() {
  Op op;
  auto handler = [&]() -> CoTryTask<void> { CO_INVOKE_OP_INFO(op, "background", state_); };

  auto res = co_await doAsPrimary(state_, std::move(handler));
  if (res.hasError()) {
    if (res.error().code() == MgmtdCode::kNotPrimary)
      XLOG_OP_INFO(op, "self is not primary, skip");
    else
      XLOG_OP_ERR(op, "failed: {}", res.error());
  }
}
}  // namespace hf3fs::mgmtd
