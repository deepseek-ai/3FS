#pragma once

#include "core/service/ConfigAdminAuth.h"
#include "core/utils/ServiceOperation.h"
#include "fbs/mgmtd/Rpc.h"
#include "mgmtd/service/MgmtdState.h"

namespace hf3fs::mgmtd {
// Local Core authorization. Every mgmtd replica can read the committed node registry.
CoTryTask<core::ConfigAdminAuth::Identity> authorizeConfigUpdate(MgmtdState &state,
                                                                 uint32_t peerIP,
                                                                 const flat::UserInfo &user,
                                                                 Duration budget);

struct ValidateStorageAdminOperation : core::ServiceOperationWithMetric<"MgmtdService", "ValidateStorageAdmin", "op"> {
  ValidateStorageAdminReq req;

  explicit ValidateStorageAdminOperation(ValidateStorageAdminReq request)
      : req(std::move(request)) {}

  String toStringImpl() const final { return "ValidateStorageAdmin"; }
  CoTryTask<ValidateStorageAdminRsp> handle(MgmtdState &state);
};
}  // namespace hf3fs::mgmtd
