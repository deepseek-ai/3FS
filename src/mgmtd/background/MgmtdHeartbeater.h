#pragma once

#include "common/utils/Coroutine.h"
#include "stubs/common/RealStubFactory.h"

namespace hf3fs::mgmtd {
struct MgmtdState;
class MgmtdHeartbeater {
 public:
  using SerdeCtxCreator = stubs::ClientContextCreator;

  MgmtdHeartbeater(MgmtdState &state, SerdeCtxCreator ctxCreator);
  ~MgmtdHeartbeater();

  CoTask<void> send();

  struct SendHeartbeatContext;

 private:
  MgmtdState &state_;
  SerdeCtxCreator ctxCreator_;

  std::unique_ptr<SendHeartbeatContext> sendHeartbeatCtx_;
};
}  // namespace hf3fs::mgmtd
