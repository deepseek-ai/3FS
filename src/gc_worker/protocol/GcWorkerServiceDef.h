#include "fbs/macros/SerdeDef.h"

DEFINE_SERDE_SERVICE_METHOD_FULL(GcWorker, echo, Echo, 1, GcWorkerReq, GcWorkerRsp)
// Method ID 2 was getGcStatus, removed in favor of enriched getDiskStatus.
DEFINE_SERDE_SERVICE_METHOD_FULL(GcWorker, getDiskStatus, GetDiskStatus, 3, GetDiskStatusReq, GetDiskStatusRsp)

#include "fbs/macros/Undef.h"
