#include "GetConfigOperation.h"

#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<GetConfigRsp> GetConfigOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));

  auto nodeType = req.nodeType;
  auto version = req.configVersion;
  if (!magic_enum::enum_contains(nodeType)) {
    CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Unknown NodeType {}", static_cast<int>(nodeType));
  }

  auto handler = [&]() -> CoTryTask<GetConfigRsp> {
    auto dataPtr = state.loadData();
    CO_RETURN_ON_ERROR(dataPtr->checkConfigVersion(*this, nodeType, version));
    auto configInfo = dataPtr->getConfig(nodeType, version, !req.exactVersion);
    co_return GetConfigRsp::create(std::move(configInfo));
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}

}  // namespace hf3fs::mgmtd
