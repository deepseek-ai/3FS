#pragma once

#include "common/serde/CallContext.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"

namespace hf3fs::serde::echo {

struct Message {
  SERDE_STRUCT_FIELD(str, std::string{});
};

SERDE_SERVICE(Service, 10000) {
  // echo(1) is read-only: it sends back what it received.
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 1>{1};
  // send back which received.
  SERDE_SERVICE_METHOD(echo, 1, Message, Message);
};

struct ServiceImpl : ServiceWrapper<ServiceImpl, Service> {
  CoTryTask<Message> echo(CallContext &, const Message &req) { co_return req; }
};

}  // namespace hf3fs::serde::echo
