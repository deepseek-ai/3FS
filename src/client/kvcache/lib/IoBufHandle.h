#pragma once

#include "client/kvcache/lib/KvCacheLib.h"
#include "client/storage/gdr/CudaContext.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::kvcache::lib {

struct IoBufHandle {
  net::RDMABuf rdmaBuf;
  int numa_node;
  std::shared_ptr<net::CudaContext::Registry> registry;

  explicit IoBufHandle(net::RDMABuf buf, int numa, std::shared_ptr<net::CudaContext::Registry> registry = {})
      : rdmaBuf(std::move(buf)),
        numa_node(numa),
        registry(std::move(registry)) {}

  const uint8_t *ptr() const { return rdmaBuf.ptr(); }
  uint8_t *ptr() { return rdmaBuf.ptr(); }
  uint64_t size() const { return rdmaBuf.size(); }
};

/// Register user buffer as RDMA buffer (call at startup).
/// Internally calls RDMABuf::createFromUserBuffer(), which registers MR with all IB devices.
/// @param numa_node  NUMA node the buffer is allocated on (-1 if unspecified).
inline Result<std::shared_ptr<IoBufHandle>> registerIoBuf(uint8_t *buf, uint64_t size, int numa_node) {
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(buf, size);
  if (!rdmaBuf) {
    return Status{.code_ = static_cast<int32_t>(StatusCode::kInvalidArg), .message = "failed to register RDMA buffer"};
  }
  return std::make_shared<IoBufHandle>(std::move(rdmaBuf), numa_node);
}

/// Slice a sub-region from a registered IO buffer (zero-cost, shared_ptr + pointer arithmetic).
/// Inherits the parent handle's numa_node.
inline std::shared_ptr<IoBufHandle> sliceIoBuf(const IoBufHandle &buf, uint64_t offset, uint64_t length) {
  auto view = buf.rdmaBuf.subrange(offset, length);
  if (!view) return nullptr;
  return std::make_shared<IoBufHandle>(std::move(view), buf.numa_node, buf.registry);
}

}  // namespace hf3fs::kvcache::lib
