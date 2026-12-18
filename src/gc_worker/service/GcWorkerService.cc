#include "GcWorkerService.h"

#include "common/serde/CallContext.h"
#include "fbs/gc_worker/SerdeService.h"

namespace hf3fs::gc_worker::server {

#define DEFINE_SERVICE_METHOD(METHOD, REQ, RESP) \
  CoTryTask<RESP> GcWorkerService::METHOD(serde::CallContext &, const REQ &req)

DEFINE_SERVICE_METHOD(echo, GcWorkerReq, GcWorkerRsp) {
  GcWorkerRsp resp;
  resp.message = req.message;
  co_return resp;
}

DEFINE_SERVICE_METHOD(getDiskStatus, GetDiskStatusReq, GetDiskStatusRsp) { co_return operator_.getDiskStatus(req); }

#undef DEFINE_SERVICE_METHOD

}  // namespace hf3fs::gc_worker::server
