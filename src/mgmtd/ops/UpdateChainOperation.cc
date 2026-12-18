#include "UpdateChainOperation.h"

#include "common/utils/StringUtils.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "mgmtd/service/helpers.h"
#include "mgmtd/service/updateChain.h"

namespace hf3fs::mgmtd {
CoTryTask<UpdateChainRsp> UpdateChainOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  if (req.chainId == 0) {
    CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Empty chain id");
  }

  if (req.targetId == 0) {
    CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Empty target id");
  }

  if (req.mode != UpdateChainReq::Mode::ADD && req.mode != UpdateChainReq::Mode::REMOVE &&
      req.mode != UpdateChainReq::Mode::FORCE_ADD && req.mode != UpdateChainReq::Mode::FORCE_REMOVE) {
    CO_RETURN_AND_LOG_OP_ERR(*this,
                             StatusCode::kInvalidArg,
                             "Unsupported mode: {}({})",
                             hf3fs::toStringView(req.mode),
                             static_cast<int>(req.mode));
  }

  auto handler = [&]() -> CoTryTask<UpdateChainRsp> {
    auto writerLock = co_await state.coScopedLock<"UpdateChain">();

    flat::ChainInfo chainInfo;
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;
      auto *cp = ri.chains().find(req.chainId);
      if (!cp) {
        CO_RETURN_AND_LOG_OP_ERR(*this, MgmtdCode::kChainNotFound, "chain: {}", req.chainId.toUnderType());
      }
      auto *tp = ri.getTargets().find(req.targetId);
      chainInfo = *cp;
      if (req.mode == UpdateChainReq::Mode::ADD && tp) {
        CO_RETURN_AND_LOG_OP_ERR(*this, MgmtdCode::kTargetExisted, "target: {}", req.targetId.toUnderType());
      }
      if (req.mode == UpdateChainReq::Mode::FORCE_ADD) {
        if (!tp) {
          CO_RETURN_AND_LOG_OP_ERR(*this, MgmtdCode::kTargetNotFound, "target: {}", req.targetId.toUnderType());
        }
        // FORCE_REMOVE retains TargetInfo for EC recovery; check actual chain membership.
        for (const auto &[chainId, chain] : ri.chains()) {
          if (chainId == req.chainId) continue;
          for (const auto &target : chain.targets) {
            if (target.targetId == req.targetId) {
              CO_RETURN_AND_LOG_OP_ERR(*this,
                                       MgmtdCode::kTargetExisted,
                                       "target {} is still in chain {}",
                                       req.targetId.toUnderType(),
                                       chainId.toUnderType());
            }
          }
        }
        bool targetAlreadyInChain = false;
        for (auto &target : cp->targets) {
          if (target.targetId == req.targetId) {
            targetAlreadyInChain = true;
            break;
          }
        }
        if (targetAlreadyInChain) {
          co_return UpdateChainRsp::create(std::move(chainInfo));
        }
      }
      if (req.mode == UpdateChainReq::Mode::FORCE_ADD) {
        bool alreadyOnline = false;
        for (auto &target : cp->targets) {
          if (target.publicState != flat::PublicTargetState::OFFLINE &&
              target.publicState != flat::PublicTargetState::LASTSRV) {
            alreadyOnline = true;
            break;
          }
        }
        if (alreadyOnline) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kTargetExisted,
                                   "Some target already online on chain {}",
                                   req.chainId.toUnderType());
        }
      }
    }

    if (req.mode == UpdateChainReq::Mode::ADD || req.mode == UpdateChainReq::Mode::FORCE_ADD) {
      // already checked req.targetId is not present in any chain,
      // directly append it into this chain
      flat::ChainTargetInfo cti;
      cti.targetId = req.targetId;
      cti.publicState = flat::PublicTargetState::OFFLINE;

      chainInfo.chainVersion = nextVersion(chainInfo.chainVersion);
      chainInfo.targets.push_back(cti);
      if (chainInfo.preferredTargetOrder.size() == chainInfo.targets.size() - 1) {
        chainInfo.preferredTargetOrder.push_back(req.targetId);
      }
    } else {
      XLOGF_IF(DFATAL,
               req.mode != UpdateChainReq::Mode::REMOVE && req.mode != UpdateChainReq::Mode::FORCE_REMOVE,
               "Invalid mode: {}",
               static_cast<int>(req.mode));
      auto tit = std::find_if(chainInfo.targets.begin(), chainInfo.targets.end(), [&](const auto &cti) {
        return cti.targetId == req.targetId;
      });
      if (tit == chainInfo.targets.end()) {
        if (req.mode == UpdateChainReq::Mode::REMOVE) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kTargetNotFound,
                                   "target {} is not found in chain {}",
                                   req.targetId.toUnderType(),
                                   req.chainId.toUnderType());
        } else {
          co_return UpdateChainRsp::create(std::move(chainInfo));
        }
      }
      if (tit->publicState != flat::PublicTargetState::OFFLINE && req.mode != UpdateChainReq::Mode::FORCE_REMOVE) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 StatusCode::kInvalidArg,
                                 "Do not allow to remove target {} from chain {}: state is {}",
                                 req.targetId.toUnderType(),
                                 req.chainId.toUnderType(),
                                 hf3fs::toStringView(tit->publicState));
      }

      chainInfo.chainVersion = nextVersion(chainInfo.chainVersion);
      chainInfo.targets.erase(tit);
      if (auto it =
              std::find(chainInfo.preferredTargetOrder.begin(), chainInfo.preferredTargetOrder.end(), req.targetId);
          it != chainInfo.preferredTargetOrder.end()) {
        chainInfo.preferredTargetOrder.erase(it);
      }
    }

    auto commitRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          if (req.mode == UpdateChainReq::Mode::REMOVE) {
            CO_RETURN_ON_ERROR(co_await state.store_.clearTargetInfo(txn, req.targetId));
          }
          co_return co_await state.store_.storeChainInfo(txn, chainInfo);
        });
    CO_RETURN_ON_ERROR(commitRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) {
      const auto &oldChain = ri.getChain(req.chainId);
      XLOG_OP_INFO(*this,
                   "{} change from {} to {}",
                   chainInfo.chainId,
                   serde::toJsonString(oldChain),
                   serde::toJsonString(chainInfo));
      ri.updateChain(req.chainId, chainInfo);
      if (req.mode == UpdateChainReq::Mode::ADD) {
        XLOGF_IF(DFATAL,
                 req.targetId != chainInfo.targets.back().targetId,
                 "targetId mismatch: {} and {}",
                 req.targetId.toUnderType(),
                 chainInfo.targets.back().targetId.toUnderType());
        ri.insertNewTarget(req.chainId, chainInfo.targets.back());
      } else if (req.mode == UpdateChainReq::Mode::FORCE_ADD) {
        ri.updateTarget(req.targetId, [&](auto &target) {
          target.base().chainId = req.chainId;
          target.base().publicState = chainInfo.targets.back().publicState;
        });
      } else if (req.mode == UpdateChainReq::Mode::REMOVE) {
        ri.removeTarget(req.chainId, req.targetId);
      }
    });

    co_return UpdateChainRsp::create(std::move(chainInfo));
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}

}  // namespace hf3fs::mgmtd
