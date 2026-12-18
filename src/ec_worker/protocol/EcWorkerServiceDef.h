#include "fbs/macros/SerdeDef.h"

DEFINE_SERDE_SERVICE_METHOD_FULL(EcWorker, echo, Echo, 1, EcWorkerReq, EcWorkerRsp)

#include "fbs/macros/Undef.h"