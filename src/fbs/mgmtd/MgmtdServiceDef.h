#include "fbs/macros/SerdeDef.h"

DEFINE_SERDE_SERVICE_METHOD(Mgmtd, getPrimaryMgmtd, GetPrimaryMgmtd, 1)
// 2 is deprecated
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, heartbeat, Heartbeat, 3)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, registerNode, RegisterNode, 4)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, getRoutingInfo, GetRoutingInfo, 5)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, setConfig, SetConfig, 6)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, getConfig, GetConfig, 7)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, setChainTable, SetChainTable, 8)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, enableNode, EnableNode, 9)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, disableNode, DisableNode, 10)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, extendClientSession, ExtendClientSession, 11)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, listClientSessions, ListClientSessions, 12)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, setNodeTags, SetNodeTags, 13)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, unregisterNode, UnregisterNode, 14)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, setChains, SetChains, 15)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, setUniversalTags, SetUniversalTags, 16)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, getUniversalTags, GetUniversalTags, 17)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, getConfigVersions, GetConfigVersions, 18)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, getClientSession, GetClientSession, 19)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, rotateLastSrv, RotateLastSrv, 20)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, listOrphanTargets, ListOrphanTargets, 21)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, setPreferredTargetOrder, SetPreferredTargetOrder, 22)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, rotateAsPreferredOrder, RotateAsPreferredOrder, 23)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, updateChain, UpdateChain, 24)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, addCrEcMapping, AddCrEcMapping, 25)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, removeChain, RemoveChain, 26)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, removeCrEcMapping, RemoveCrEcMapping, 27)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, disableTarget, DisableTarget, 28)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, updateCrEcMapping, UpdateCrEcMapping, 29)
// 30 is deprecated
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, listUniversalTags, ListUniversalTags, 31)
DEFINE_SERDE_SERVICE_METHOD(Mgmtd, validateStorageAdmin, ValidateStorageAdmin, 32)
// getRoutingInfo sent by a follower mgmtd to the primary (mgmtd::RoutingInfoRelay), under an id of its
// own so that the primary admits it apart from the getRoutingInfo requests of clients (MgmtdServer).
DEFINE_SERDE_SERVICE_METHOD_FULL(Mgmtd,
                                 getRoutingInfoForRelay,
                                 GetRoutingInfoForRelay,
                                 33,
                                 GetRoutingInfoReq,
                                 GetRoutingInfoRsp)

#include "fbs/macros/Undef.h"
