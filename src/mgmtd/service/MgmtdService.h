#pragma once

#include <type_traits>

#include "RoutingInfoSerdeCache.h"
#include "common/serde/CallContext.h"
#include "fbs/mgmtd/MgmtdServiceBase.h"
#include "fbs/mgmtd/Rpc.h"

namespace hf3fs::mgmtd {
class MgmtdOperator;
class MgmtdService : public serde::ServiceWrapper<MgmtdService, MgmtdServiceBase> {
 public:
  MgmtdService(MgmtdOperator &opr)
      : operator_(opr) {}

#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, name, Name, id, reqtype, rsptype) \
  CoTryTask<rsptype> name(serde::CallContext &ctx, const reqtype &req);

#include "fbs/mgmtd/MgmtdServiceDef.h"

 private:
  // For getRoutingInfo and getRoutingInfoForRelay serve the response from a serialized +
  // single-flight cache keyed by the routing info shared_ptr identity, writing the cached serialized
  // payload straight into the call context. The helper is a template so the cache-specific code is only
  // instantiated for the matching response type and discarded (uninstantiated) for every other method.
  template <uint16_t id, class Rsp>
  CoTask<bool> maybeServeRoutingInfoFromCache(serde::CallContext &ctx, const Result<Rsp> &result) {
    if constexpr ((id == MgmtdServiceBase<>::getRoutingInfoMethodId ||
                   id == MgmtdServiceBase<>::getRoutingInfoForRelayMethodId) &&
                  std::is_same_v<Rsp, GetRoutingInfoRsp>) {
      // The routing info response is typically large; pre-size the send buffer to avoid reallocation
      // and extra copies while serializing it (applies to both the cached and the normal send path).
      ctx.responseOptions().largeObjectSerialization = true;
      if (result.hasValue() && !ctx.isHttp()) {
        // Clients that asked for payload-only compression (serde::EssentialFlags::CompressPayload)
        // can be served the cached ZSTD-compressed payload bytes directly, skipping the per-request
        // compression of the whole packet.
        const auto &compression = ctx.responseOptions().compression;
        if (compression.payloadOnly && compression) {
          auto compressed =
              co_await routingInfoSerdeCache_.getCompressed(result.value(), compression.level, compression.threshold);
          if (compressed != nullptr) {
            ctx.writeCompressedPayloadResponse(*compressed);
            co_return true;
          }
        }
        // Fallback / legacy path: serve the cached uncompressed serialization; the send path still
        // compresses the whole packet per request when the client asked for compression.
        auto bytes = co_await routingInfoSerdeCache_.getSerialized(result.value());
        ctx.writeSerializedResponse(*bytes);
        co_return true;
      }
    }
    co_return false;
  }

  MgmtdOperator &operator_;
  RoutingInfoSerdeCache routingInfoSerdeCache_;
};
}  // namespace hf3fs::mgmtd
