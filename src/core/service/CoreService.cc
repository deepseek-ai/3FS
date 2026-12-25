#include "CoreService.h"

#include "core/service/ops/Include.h"
#include "core/utils/runOp.h"

namespace hf3fs::core {

#define DEFINE_CORE_METHOD(name, Name)                                                    \
  CoTryTask<Name##Rsp> CoreService::name(serde::CallContext &ctx, const Name##Req &req) { \
    Name##Operation op(req);                                                              \
    CO_INVOKE_OP_INFO(op, ctx.peer());                                                    \
  }

DEFINE_CORE_METHOD(echo, Echo)
DEFINE_CORE_METHOD(getConfig, GetConfig)
DEFINE_CORE_METHOD(renderConfig, RenderConfig)
DEFINE_CORE_METHOD(getLastConfigUpdateRecord, GetLastConfigUpdateRecord)
#undef DEFINE_CORE_METHOD

CoTryTask<HotUpdateConfigRsp> CoreService::hotUpdateConfig(serde::CallContext &ctx, const HotUpdateConfigReq &req) {
  HotUpdateConfigOperation op(req);
  CO_INVOKE_OP_INFO(op, ctx.peer(), configAdminAuth_, ctx);
}

CoTryTask<ShutdownRsp> CoreService::shutdown(serde::CallContext &ctx, const ShutdownReq &req) {
  ShutdownOperation op(req);
  CO_INVOKE_OP_INFO(op, ctx.peer(), configAdminAuth_, ctx);
}

}  // namespace hf3fs::core
