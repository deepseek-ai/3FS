#pragma once

#include "common/net/Waiter.h"
#include "common/serde/CallContext.h"
#include "common/serde/Service.h"

namespace hf3fs::net {

struct RequestStatusReq {
  SERDE_STRUCT_FIELD(uuid, uint64_t{});
};

struct RequestStatusRsp {
  SERDE_STRUCT_FIELD(pending, false);
};

// Reverse RPC for checking request liveness and validating borrowed buffers after RDMA Reads.
SERDE_SERVICE(RequestStatus, 13) {
  // Connection plumbing must remain reachable over an established connection.
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(query, 1, RequestStatusReq, RequestStatusRsp);
};

class RequestStatusImpl : public serde::ServiceWrapper<RequestStatusImpl, RequestStatus> {
 public:
  CoTryTask<RequestStatusRsp> query(serde::CallContext &ctx, const RequestStatusReq &req) {
    // The waiter is removed before completion or timeout lets its caller proceed or reuse buffers.
    // A positive result confirms current request liveness and validates an already completed read;
    // it neither reserves the waiter until commit nor permits later access to those buffers.
    co_return RequestStatusRsp{Waiter::instance().contains(req.uuid, ctx.transport().get())};
  }
};

}  // namespace hf3fs::net
