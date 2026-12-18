#pragma once

#include "common/app/AppInfo.h"
#include "common/serde/Serde.h"
#include "common/serde/SerdeHelper.h"
#include "common/serde/Service.h"

namespace hf3fs::ec_worker {

struct EcWorkerReq {
  SERDE_STRUCT_FIELD(message, String{});
};

struct EcWorkerRsp {
  SERDE_STRUCT_FIELD(message, String{});
};

SERDE_SERVICE(EcWorkerSerde, 0xF0) {
  // Read-only methods (callable under the read-only whitelist); other methods not
  // listed default to write (rejected under the read-only whitelist).
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 1>{1 /* echo */};

  SERDE_SERVICE_METHOD(echo, 1, EcWorkerReq, EcWorkerRsp);
};

}  // namespace hf3fs::ec_worker
