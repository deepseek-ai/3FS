#pragma once

#include <array>

#include "Rpc.h"
#include "common/serde/Service.h"

namespace hf3fs::core {
SERDE_SERVICE_2(CoreServiceBase, Core, 10001) {
  // Read-only methods (callable under the read-only whitelist): echo(1), getConfig(2),
  // renderConfig(3), getLastConfigUpdateRecord(5).
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 4>{1, 2, 3, 5};
  // Admin methods (only callable from the admin whitelist): hotUpdateConfig(4) and
  // shutdown(6), so neither rw nor ro peers can change config or shut down servers.
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 2>{4, 6};
#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  SERDE_SERVICE_METHOD(name, id, reqtype, rsptype);
#include "CoreServiceDef.h"
};
}  // namespace hf3fs::core
