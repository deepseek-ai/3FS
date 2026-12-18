#pragma once

#include "core/utils/ServiceOperation.h"
#include "fbs/mgmtd/Rpc.h"
#include "mgmtd/service/MgmtdState.h"

namespace hf3fs::mgmtd {
struct DisableTargetOperation : core::ServiceOperationWithMetric<"MgmtdService", "DisableTarget", "op"> {
  DisableTargetReq req;

  explicit DisableTargetOperation(DisableTargetReq r)
      : req(std::move(r)) {}

  String toStringImpl() const final { return fmt::format("DisableTarget {}", req.targetId); }

  CoTryTask<DisableTargetRsp> handle(MgmtdState &state);
};
}  // namespace hf3fs::mgmtd
