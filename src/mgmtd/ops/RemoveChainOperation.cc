#include "RemoveChainOperation.h"

#include "fbs/mgmtd/NodeConversion.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<RemoveChainRsp> RemoveChainOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  auto chainId = req.chainId;
  auto handler = [&]() -> CoTryTask<RemoveChainRsp> {
    auto writerLock = co_await state.coScopedLock<"RemoveChain">();
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;
      if (!ri.chains().count(chainId)) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "chain {} not found", chainId);
      }
      const auto &ci = ri.getChain(chainId);
      if (!ci.targets.empty()) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "chain {} not empty", ci);
      }
    }

    auto persistRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.clearChainInfo(txn, chainId);
        });
    CO_RETURN_ON_ERROR(persistRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) { ri.eraseChain(chainId); });
    co_return RemoveChainRsp::create();
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd