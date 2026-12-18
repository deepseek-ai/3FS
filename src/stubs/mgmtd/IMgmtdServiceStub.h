#pragma once

#include "common/utils/Duration.h"
#include "fbs/mgmtd/Rpc.h"

namespace hf3fs::mgmtd {

class IMgmtdServiceStub {
 public:
  using InterfaceType = IMgmtdServiceStub;

  virtual ~IMgmtdServiceStub() = default;

  // closeTransportOnTimeout: whether a timeout on this RPC tears down the underlying transport
  // (IB QP). All mgmtd RPCs are pure two-sided message RPCs, so callers should pass false (the
  // safe default) to keep the connection and avoid IBConnect reconnect storms against a busy
  // mgmtd; dead QPs are still detected via checkConnections() on every timeout. Callers pass the
  // value read from their own config at call time (MgmtdClient::Config::close_transport_on_timeout
  // / MgmtdConfig::close_transport_on_timeout). The flag is ignored by mock stubs.
#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  virtual CoTryTask<rsptype> name(const reqtype &req, bool closeTransportOnTimeout) = 0;
#include "fbs/mgmtd/MgmtdServiceDef.h"

  // A separate bounded path for storage authorization, independent of the
  // shared mgmtd client's heartbeat actor. Old/custom stubs must fail closed.
  virtual CoTryTask<ValidateStorageAdminRsp> validateStorageAdmin(const ValidateStorageAdminReq &, Duration) {
    co_return makeError(StatusCode::kNotImplemented, "Bounded storage admin validation is not implemented");
  }

  // getRoutingInfo with its own timeout instead of the net client's default. Not a separate RPC: the
  // real stub sends the same request, and stubs that do not override it (mocks) ignore the timeout.
  virtual CoTryTask<GetRoutingInfoRsp> getRoutingInfoWithTimeout(const GetRoutingInfoReq &req,
                                                                 Duration /*timeout*/,
                                                                 bool closeTransportOnTimeout) {
    co_return co_await getRoutingInfo(req, closeTransportOnTimeout);
  }

  // getRoutingInfoForRelay with its own timeout, the same way.
  virtual CoTryTask<GetRoutingInfoRsp> getRoutingInfoForRelayWithTimeout(const GetRoutingInfoReq &req,
                                                                         Duration /*timeout*/,
                                                                         bool closeTransportOnTimeout) {
    co_return co_await getRoutingInfoForRelay(req, closeTransportOnTimeout);
  }
};
}  // namespace hf3fs::mgmtd
