#include "MgmtdServiceStub.h"

#include "common/net/RequestOptions.h"
#include "common/serde/ClientContext.h"
#include "common/serde/ClientMockContext.h"
#include "fbs/mgmtd/MgmtdServiceClient.h"

namespace hf3fs::mgmtd {
// All mgmtd RPCs are pure two-sided message RPCs (no one-sided RDMA), so by default a request
// timeout does not close the transport. Keeping the connection avoids IBConnect reconnect storms
// against a busy mgmtd, which would otherwise amplify the overload. The behavior is controlled by
// the closeTransportOnTimeout parameter, which callers pass from their own config at call time
// (MgmtdClient::Config::close_transport_on_timeout / MgmtdConfig::close_transport_on_timeout).
#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype)                      \
  template <typename Ctx>                                                                            \
  CoTryTask<rsptype> svc##ServiceStub<Ctx>::name(const reqtype &req, bool closeTransportOnTimeout) { \
    net::UserRequestOptions options;                                                                 \
    options.closeTransportOnTimeout = closeTransportOnTimeout;                                       \
    co_return co_await svc##ServiceClient<>::send<#name>(ctx_, req, &options);                       \
  }
#include "fbs/mgmtd/MgmtdServiceDef.h"

template <typename Ctx>
CoTryTask<ValidateStorageAdminRsp> MgmtdServiceStub<Ctx>::validateStorageAdmin(const ValidateStorageAdminReq &req,
                                                                               Duration timeout) {
  // ClientContext budgets connection acquisition and response waiting separately.
  // Split the remaining budget between them; the caller also rejects responses
  // received after its total deadline, including scheduling delays.
  if (timeout <= 1_ns) co_return makeError(RPCCode::kTimeout, "Storage admin validation deadline expired");
  net::UserRequestOptions options;
  options.timeout = Duration(std::chrono::nanoseconds(timeout.count() / 2));
  options.closeTransportOnTimeout = false;
  co_return co_await MgmtdServiceClient<>::send<"validateStorageAdmin">(ctx_, req, &options);
}

template <typename Ctx>
CoTryTask<GetRoutingInfoRsp> MgmtdServiceStub<Ctx>::getRoutingInfoWithTimeout(const GetRoutingInfoReq &req,
                                                                              Duration timeout,
                                                                              bool closeTransportOnTimeout) {
  net::UserRequestOptions options;
  options.timeout = timeout;
  options.closeTransportOnTimeout = closeTransportOnTimeout;
  co_return co_await MgmtdServiceClient<>::send<"getRoutingInfo">(ctx_, req, &options);
}

template <typename Ctx>
CoTryTask<GetRoutingInfoRsp> MgmtdServiceStub<Ctx>::getRoutingInfoForRelayWithTimeout(const GetRoutingInfoReq &req,
                                                                                      Duration timeout,
                                                                                      bool closeTransportOnTimeout) {
  net::UserRequestOptions options;
  options.timeout = timeout;
  options.closeTransportOnTimeout = closeTransportOnTimeout;
  co_return co_await MgmtdServiceClient<>::send<"getRoutingInfoForRelay">(ctx_, req, &options);
}

template class MgmtdServiceStub<serde::ClientContext>;
template class MgmtdServiceStub<serde::ClientMockContext>;
}  // namespace hf3fs::mgmtd
