#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::blob_kv {

/// Wraps an RDMABufPool with tryAlloc / deadline-bounded alloc.
/// Shared by read and write paths (single pool; callers only block while
/// holding zero buffers, so there is no deadlock).
/// Memory is lazy-allocated: the pool is created at construction but actual memalign + ibv_reg_mr
/// happens on the first tryAlloc(); subsequent calls recycle from the free list.
class ChunkBufAllocator {
 public:
  ChunkBufAllocator(uint64_t bufSize, uint64_t totalBudget);

  /// Non-blocking allocation attempt. Returns nullopt if pool is temporarily exhausted.
  std::optional<net::RDMABuf> tryAlloc();

  /// Blocking allocation (semaphore wait, woken on buffer release), bounded by
  /// `deadline`. Returns nullopt if no buffer is obtained.
  CoTask<std::optional<net::RDMABuf>> alloc(SteadyClock::time_point deadline);

  /// Single buffer size (= chunk_size, typically 16MiB).
  uint64_t bufSize() const { return bufSize_; }

  /// Number of currently free buffers in the pool.
  size_t freeCount() const;

  /// Total number of buffers in the pool.
  size_t totalCount() const;

 private:
  uint64_t bufSize_;
  std::shared_ptr<net::RDMABufPool> pool_;
};

}  // namespace hf3fs::blob_kv
