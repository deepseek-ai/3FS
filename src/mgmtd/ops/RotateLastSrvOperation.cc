#include "RotateLastSrvOperation.h"

#include "common/utils/StringUtils.h"
#include "mgmtd/service/helpers.h"
#include "mgmtd/service/updateChain.h"

namespace hf3fs::mgmtd {
CoTryTask<RotateLastSrvRsp> RotateLastSrvOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  if (req.chainId == 0) {
    CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Empty chain id");
  }

  auto handler = [&]() -> CoTryTask<RotateLastSrvRsp> {
    auto writerLock = co_await state.coScopedLock<"RotateLastSrv">();

    flat::ChainInfo chainInfo;
    std::vector<ChainTargetInfoEx> oldTargets;
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;
      auto *cp = ri.chains().find(req.chainId);
      if (!cp) {
        CO_RETURN_AND_LOG_OP_ERR(*this, MgmtdCode::kChainNotFound, "chain: {}", req.chainId.toUnderType());
      }
      chainInfo = *cp;
      for (const auto &ti : chainInfo.targets) {
        auto *tp = ri.getTargets().find(ti.targetId);
        XLOGF_IF(FATAL, !tp, "Target not found. chain: {}. target: {}", req.chainId, ti.targetId);
        oldTargets.emplace_back(tp->base());
      }
    }

    std::vector<ChainTargetInfoEx> newTargets;
    if (!req.first) {
      newTargets = rotateLastSrv(oldTargets);
    } else {
      auto id = *req.first;
      if (!std::any_of(oldTargets.begin(), oldTargets.end(), [id](const ChainTargetInfoEx &info) {
            return info.targetId == id;
          })) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "{} not found in chain", id);
      }
      newTargets = rotateAsFirst(oldTargets, id);
    }
    if (oldTargets == newTargets) {
      co_return RotateLastSrvRsp::create(std::move(chainInfo));
    }

    chainInfo.chainVersion = nextVersion(chainInfo.chainVersion);
    chainInfo.targets.clear();
    for (const auto &ti : newTargets) {
      chainInfo.targets.push_back(ti);
    }

    auto commitRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.storeChainInfo(txn, chainInfo);
        });
    CO_RETURN_ON_ERROR(commitRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) {
      const auto &oldChain = ri.getChain(chainInfo.chainId);
      XLOG_OP_INFO(*this,
                   "{} change from {} to {}",
                   chainInfo.chainId,
                   serde::toJsonString(oldChain),
                   serde::toJsonString(chainInfo));
      ri.updateChain(chainInfo.chainId, chainInfo);
      auto steadyNow = SteadyClock::now();
      for (const auto &cti : chainInfo.targets) {
        ri.updateTarget(cti.targetId, [&](auto &ti) { ti.base().publicState = cti.publicState; });
        state.hotData_.getOrCreateTarget(cti.targetId).setSteadyTs(steadyNow);
      }
    });

    co_return RotateLastSrvRsp::create(std::move(chainInfo));
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}

}  // namespace hf3fs::mgmtd
