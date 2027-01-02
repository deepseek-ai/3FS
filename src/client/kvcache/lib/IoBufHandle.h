#pragma once

#include "client/kvcache/lib/KvCacheLib.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/StatusCode.h"

namespace hf3fs::kvcache::lib {

struct IoBufHandle {
  // Destroy the MR before releasing the optional backing mapping.
  std::shared_ptr<void> backing;
  net::RDMABuf rdmaBuf;
  int numa_node;

  explicit IoBufHandle(net::RDMABuf buf, int numa)
      : rdmaBuf(std::move(buf)),
        numa_node(numa) {}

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
  auto slice = std::make_shared<IoBufHandle>(buf.rdmaBuf.subrange(offset, length), buf.numa_node);
  slice->backing = buf.backing;
  return slice;
}

}  // namespace hf3fs::kvcache::lib
