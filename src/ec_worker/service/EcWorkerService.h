#pragma once

#include "EcWorkerOperator.h"
#include "common/serde/CallContext.h"
#include "fbs/ec_worker/SerdeService.h"

namespace hf3fs::ec_worker::server {

class EcWorkerService : public serde::ServiceWrapper<EcWorkerService, EcWorkerSerde> {
 public:
  EcWorkerService(EcWorkerOperator &op)
      : operator_(op) {}

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  CoTryTask<rsptype> name(serde::CallContext &ctx, const reqtype &req);

#include "ec_worker/protocol/EcWorkerServiceDef.h"

#undef DEFINE_SERDE_SERVICE_METHOD_FULL

 private:
  [[maybe_unused]] EcWorkerOperator &operator_;
};

}  // namespace hf3fs::ec_worker::server
