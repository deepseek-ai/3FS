#pragma once

#include "IMgmtdServiceStub.h"

namespace hf3fs::mgmtd {
template <typename Ctx>
class MgmtdServiceStub : public IMgmtdServiceStub {
 public:
  using ContextType = Ctx;
  explicit MgmtdServiceStub(ContextType ctx)
      : ctx_(std::move(ctx)) {}

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  CoTryTask<rsptype> name(const reqtype &req, bool closeTransportOnTimeout) override;

#include "fbs/mgmtd/MgmtdServiceDef.h"

  CoTryTask<ValidateStorageAdminRsp> validateStorageAdmin(const ValidateStorageAdminReq &req,
                                                          Duration timeout) override;
  CoTryTask<GetRoutingInfoRsp> getRoutingInfoWithTimeout(const GetRoutingInfoReq &req,
                                                         Duration timeout,
                                                         bool closeTransportOnTimeout) override;
  CoTryTask<GetRoutingInfoRsp> getRoutingInfoForRelayWithTimeout(const GetRoutingInfoReq &req,
                                                                 Duration timeout,
                                                                 bool closeTransportOnTimeout) override;

 private:
  ContextType ctx_;
};
}  // namespace hf3fs::mgmtd
