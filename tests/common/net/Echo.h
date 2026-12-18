#pragma once

#include <array>

#include "common/net/ib/RDMABuf.h"
#include "common/serde/Service.h"

namespace hf3fs::net::test {

struct EchoReq {
  SERDE_STRUCT_FIELD(val, std::string{});
  SERDE_STRUCT_FIELD(rdma_bufs, std::vector<RDMARemoteBuf>{});
};

struct EchoRsp {
  SERDE_STRUCT_FIELD(val, std::string{});
};

struct HelloReq {
  SERDE_STRUCT_FIELD(val, std::string{});
};

struct HelloRsp {
  SERDE_STRUCT_FIELD(val, std::string{});
  SERDE_STRUCT_FIELD(idx, uint32_t{});
};

SERDE_SERVICE(Echo, 86) {
  // Method access table for access control integration tests: echo(1)/hello(2) are
  // read-only; fail(3) is not listed and defaults to write; adminOp(4) is admin-only.
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 2>{1, 2};
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 1>{4};
  SERDE_SERVICE_METHOD(echo, 1, EchoReq, EchoRsp);
  SERDE_SERVICE_METHOD(hello, 2, HelloReq, HelloRsp);
  SERDE_SERVICE_METHOD(fail, 3, HelloReq, HelloRsp);
  SERDE_SERVICE_METHOD(adminOp, 4, HelloReq, HelloRsp);
};

}  // namespace hf3fs::net::test
