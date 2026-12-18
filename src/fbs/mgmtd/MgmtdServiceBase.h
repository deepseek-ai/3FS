#pragma once

#include <array>

#include "Rpc.h"
#include "common/serde/Service.h"

namespace hf3fs::mgmtd {
SERDE_SERVICE_2(MgmtdServiceBase, Mgmtd, 217) {
  // Read-only methods (callable under the read-only whitelist); other methods not
  // listed default to write (rejected under the read-only whitelist).
  // extendClientSession(11) is required for read-only clients to renew their session.
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 9>{1, 5, 7, 11, 12, 17, 18, 19, 21};
  // Admin methods (only callable from the admin whitelist): cluster-mutating ops
  // driven by admin_cli / ops tooling — registerNode(4), setConfig(6),
  // setChainTable(8), enableNode(9), disableNode(10), setNodeTags(13),
  // unregisterNode(14), setChains(15), setUniversalTags(16), rotateLastSrv(20),
  // setPreferredTargetOrder(22), rotateAsPreferredOrder(23), updateChain(24) —
  // plus heartbeat(3): it is only sent by server nodes (META/STORAGE/MGMTD, see
  // HeartbeatInfo; MgmtdClientForClient disables auto heartbeat), which must be in
  // the admin list anyway, and a forged heartbeat from a compromised rw client
  // could corrupt cluster state.
  // validateStorageAdmin(32) is sent by storage nodes before privileged operations.
  // getRoutingInfoForRelay(33) is only sent by follower mgmtds and skips the routing info pool
  // (MgmtdServer): a client must not use it to get around that pool.
  static constexpr auto kAdminMethodIds =
      std::array<uint16_t, 16>{3, 4, 6, 8, 9, 10, 13, 14, 15, 16, 20, 22, 23, 24, 32, 33};
#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
 public:                                                                        \
  static constexpr uint16_t name##MethodId = id;                                \
  SERDE_SERVICE_METHOD_REFL(name, id, reqtype, rsptype);
#include "MgmtdServiceDef.h"
};
}  // namespace hf3fs::mgmtd
