#pragma once

#include "GcWorkerOperator.h"
#include "common/serde/CallContext.h"
#include "fbs/gc_worker/SerdeService.h"

namespace hf3fs::gc_worker::server {

class GcWorkerService : public serde::ServiceWrapper<GcWorkerService, GcWorkerSerde> {
 public:
  GcWorkerService(GcWorkerOperator &op)
      : operator_(op) {}

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  CoTryTask<rsptype> name(serde::CallContext &ctx, const reqtype &req);

#include "gc_worker/protocol/GcWorkerServiceDef.h"

#undef DEFINE_SERDE_SERVICE_METHOD_FULL

 private:
  GcWorkerOperator &operator_;
};

}  // namespace hf3fs::gc_worker::server
