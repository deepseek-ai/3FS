#pragma once

#include "core/utils/ServiceOperation.h"
#include "fbs/mgmtd/Rpc.h"
#include "mgmtd/service/MgmtdState.h"

namespace hf3fs::mgmtd {
struct UpdateCrEcMappingOperation : core::ServiceOperationWithMetric<"MgmtdService", "RegisterNode", "op"> {
  UpdateCrEcMappingReq req;

  explicit UpdateCrEcMappingOperation(UpdateCrEcMappingReq r)
      : req(std::move(r)) {}

  String toStringImpl() const final {
    return fmt::format("UpdateCrEcMapping {}, CR version {} -> EC version {}",
                       req.mappingId.toUnderType(),
                       req.crChainTableVersion.toUnderType(),
                       req.ecChainTableVersion.toUnderType());
  }

  CoTryTask<UpdateCrEcMappingRsp> handle(MgmtdState &state);
};
}  // namespace hf3fs::mgmtd
