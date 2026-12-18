#include "RemoveCrEcMappingOperation.h"

#include "fbs/mgmtd/NodeConversion.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<RemoveCrEcMappingRsp> RemoveCrEcMappingOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  auto handler = [&]() -> CoTryTask<RemoveCrEcMappingRsp> {
    auto writerLock = co_await state.coScopedLock<"RemoveCrEcMapping">();
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;
      if (!ri.crEcMappings.contains(req.mappingId)) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Mapping id not exist");
      }
    }
    auto persistRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.clearCrEcMappingInfo(txn, req.mappingId);
        });
    CO_RETURN_ON_ERROR(persistRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) { ri.crEcMappings.erase(req.mappingId); });

    co_return RemoveCrEcMappingRsp::create();
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}

}  // namespace hf3fs::mgmtd
