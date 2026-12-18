#pragma once

#include "fbs/meta/Service.h"

namespace hf3fs::meta::server {
class MetaOperator;

// Registry of JSON operations: capabilities (diagnostic) and chown (setAttr on the bound fd or its named child).
// The registry, JSON schema, permissions and implementations live on the server.
// Adding an operation must not require changes to the FUSE/client protocol.
struct JsonOperations {
  static serde::MethodAccess access(const JsonReq &req);
  static CoTryTask<JsonRsp> execute(MetaOperator &meta, const JsonReq &req);
};
}  // namespace hf3fs::meta::server
