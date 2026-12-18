#include "MgmtdService.h"

#include "MgmtdOperator.h"

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype)        \
  CoTryTask<rsptype> svc##Service::name(serde::CallContext &ctx, const reqtype &req) { \
    auto result = co_await operator_.name(req, net::PeerInfo{ctx.peer()});             \
    co_await maybeServeRoutingInfoFromCache<id>(ctx, result);                          \
    co_return result;                                                                  \
  }

namespace hf3fs::mgmtd {
#include "fbs/mgmtd/MgmtdServiceDef.h"
}  // namespace hf3fs::mgmtd
