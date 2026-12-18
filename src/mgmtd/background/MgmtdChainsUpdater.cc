#include "MgmtdChainsUpdater.h"

#include "core/utils/ServiceOperation.h"
#include "core/utils/runOp.h"
#include "mgmtd/service/MgmtdState.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {
struct Op : core::ServiceOperationWithMetric<"MgmtdService", "UpdateChains", "bg"> {
  String toStringImpl() const final { return "UpdateChains"; }

  CoTryTask<SteadyTime> handle(MgmtdState &state, SteadyTime lastUpdateTs, bool lastAdjustTargetOrderFlag) {
    auto writerLock = co_await state.coScopedLock<"UpdateChains">();

    robin_hood::unordered_set<flat::ChainId> candidateChains;
    std::vector<flat::ChainInfo> changedChains;
    bool needPromoteRoutingInfoVersion = false;

    auto steadyNow = SteadyClock::now();
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;

      for (const auto &[tid, ti] : ri.getTargets()) {
        // Read timestamp from hot data (sole authority).
        auto *h = state.hotData_.findTarget(tid);
        auto targetSteadyTs = h ? h->getSteadyTs() : SteadyTime{};
        if (targetSteadyTs > lastUpdateTs) {
          candidateChains.insert(ti.base().chainId);
        } else if (!lastAdjustTargetOrderFlag && state.config_.try_adjust_target_order_as_preferred()) {
          candidateChains.insert(ti.base().chainId);
        }
        needPromoteRoutingInfoVersion |= ti.importantInfoChangedTime > lastUpdateTs;
      }

      for (auto chainId : candidateChains) {
        dataPtr->appendChangedChains(chainId, changedChains, state.config_.try_adjust_target_order_as_preferred());
      }
    }

    if (changedChains.empty()) {
      if (!needPromoteRoutingInfoVersion) co_return steadyNow;
      // Promote-only (localState/nodeId changed, no chain content change): don't bump
      // versions directly — the heartbeat storm after a mgmtd restart floods this path.
      // Flag routingInfoChanged and let MgmtdRoutingInfoVersionUpdater do one paired bump.
      state.rcuUpdateData([](MgmtdData &data) { data.routingInfo.routingInfoChanged = true; });
      co_return steadyNow;
    }

    size_t updateBatch = std::max(state.config_.update_chains_batch(), 1u);
    for (size_t first = 0; first < changedChains.size(); first += updateBatch) {
      auto last = std::min(first + updateBatch, changedChains.size());
      auto commitRes =
          co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
            for (size_t idx = first; idx < last; idx++) {
              CO_RETURN_ON_ERROR(co_await state.store_.storeChainInfo(txn, changedChains[idx]));
            }
            co_return Void{};
          });
      CO_RETURN_ON_ERROR(commitRes);
    }

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) {
      ri.applyChainTargetChanges(*this, changedChains);
    });

    // Sync hot data for all targets in changed chains.
    for (const auto &chain : changedChains) {
      for (const auto &cti : chain.targets) {
        state.hotData_.getOrCreateTarget(cti.targetId).setSteadyTs(steadyNow);
      }
    }

    co_return steadyNow;
  }
};
}  // namespace

MgmtdChainsUpdater::MgmtdChainsUpdater(MgmtdState &state)
    : state_(state) {}

CoTask<void> MgmtdChainsUpdater::update(SteadyTime &lastUpdateTs) {
  Op op;

  auto handler = [&]() -> CoTryTask<SteadyTime> {
    CO_INVOKE_OP_INFO(op, "background", state_, lastUpdateTs, lastAdjustTargetOrderFlag);
  };

  auto res = co_await doAsPrimary(state_, std::move(handler));
  if (res.hasError()) {
    if (res.error().code() == MgmtdCode::kNotPrimary)
      XLOGF(INFO, "Mgmtd: self is not primary, skip updateChains");
    else
      XLOG_OP_ERR(op, "failed: {}", res.error());
  } else {
    lastUpdateTs = *res;
    lastAdjustTargetOrderFlag = state_.config_.try_adjust_target_order_as_preferred();
  }
}
}  // namespace hf3fs::mgmtd
