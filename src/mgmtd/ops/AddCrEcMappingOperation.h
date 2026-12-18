#pragma once

#include "core/utils/ServiceOperation.h"
#include "fbs/mgmtd/Rpc.h"
#include "mgmtd/service/MgmtdState.h"

namespace hf3fs::mgmtd {
struct AddCrEcMappingOperation : core::ServiceOperationWithMetric<"MgmtdService", "RegisterNode", "op"> {
  AddCrEcMappingReq req;

  explicit AddCrEcMappingOperation(AddCrEcMappingReq r)
      : req(std::move(r)) {}

  String toStringImpl() const final {
    return fmt::format("AddCrEcMapping {}, CR table {}/{} (group size: {}) -> EC table {}/{} ({} + {})",
                       req.crEcMapping.crEcMappingId.toUnderType(),
                       req.crEcMapping.crChainTableId.toUnderType(),
                       req.crEcMapping.crChainTableVersion.toUnderType(),
                       req.crEcMapping.crGroupSize,
                       req.crEcMapping.ecChainTableId.toUnderType(),
                       req.crEcMapping.ecChainTableVersion.toUnderType(),
                       req.crEcMapping.encodingArgs.dataFragments,
                       req.crEcMapping.encodingArgs.parityFragments);
  }

  CoTryTask<AddCrEcMappingRsp> handle(MgmtdState &state);
};
}  // namespace hf3fs::mgmtd
