#include "EcWorkerService.h"

#include "common/serde/CallContext.h"
#include "fbs/ec_worker/SerdeService.h"

namespace hf3fs::ec_worker::server {

#define DEFINE_SERVICE_METHOD(METHOD, REQ, RESP) \
  CoTryTask<RESP> EcWorkerService::METHOD(serde::CallContext &, const REQ &req)

DEFINE_SERVICE_METHOD(echo, EcWorkerReq, EcWorkerRsp) {
  EcWorkerRsp resp;
  resp.message = req.message;
  co_return resp;
}

#undef DEFINE_SERVICE_METHOD

}  // namespace hf3fs::ec_worker::server
