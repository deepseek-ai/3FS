#pragma once

#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "common/net/ib/RDMABuf.h"

namespace hf3fs::net {

// Bound to the caller's CUcontext, not the current worker thread or NUMA node.
// All methods are blocking and restore the worker's previous context.
class CudaContext : public std::enable_shared_from_this<CudaContext> {
 public:
  // One registry per SDK instance. Never reuse MRs after a client restart.
  class Registry {
   public:
    Result<RDMABuf> registerBuffer(void *address, size_t length);

   private:
    std::mutex mutex_;
    std::vector<std::weak_ptr<CudaContext>> contexts_;
  };
  ~CudaContext();

  bool needsFlush() const;
  Result<Void> flushWrites();
  Result<std::vector<uint32_t>> checksums(std::span<const RDMABuf> buffers);
  Result<Void> transform(std::span<const RDMABuf> inputs,
                         std::span<const RDMABuf> outputs,
                         std::span<const uint8_t> coefficients);
  Result<Void> copy(const RDMABuf &dst, const RDMABuf &src, size_t length, bool zeroPad = false);
  Result<RDMABuf> workspace(size_t length);

 private:
  CudaContext();
  Result<RDMABuf> exportBuffer(uintptr_t address, size_t length);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hf3fs::net
