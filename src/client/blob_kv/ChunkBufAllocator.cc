#include "client/blob_kv/ChunkBufAllocator.h"

#include <folly/logging/xlog.h>

namespace hf3fs::blob_kv {

ChunkBufAllocator::ChunkBufAllocator(uint64_t bufSize, uint64_t totalBudget)
    : bufSize_(bufSize) {
  if (bufSize == 0) [[unlikely]] {
    XLOGF(FATAL, "ChunkBufAllocator: bufSize must not be 0 (totalBudget={})", totalBudget);
  }
  size_t count = totalBudget / bufSize;
  pool_ = net::RDMABufPool::create(bufSize, count);
}

std::optional<net::RDMABuf> ChunkBufAllocator::tryAlloc() { return pool_->tryAllocate(); }

CoTask<std::optional<net::RDMABuf>> ChunkBufAllocator::alloc(SteadyClock::time_point deadline) {
  std::optional<folly::Duration> timeout;
  if (deadline != SteadyClock::time_point::max()) {
    auto now = SteadyClock::now();
    if (now >= deadline) {
      co_return std::nullopt;
    }
    timeout = std::chrono::duration_cast<folly::Duration>(deadline - now);
  }
  auto buf = co_await pool_->allocate(timeout);
  if (!buf) {
    co_return std::nullopt;
  }
  co_return buf;
}

size_t ChunkBufAllocator::freeCount() const { return pool_->freeCnt(); }

size_t ChunkBufAllocator::totalCount() const { return pool_->bufCnt(); }

}  // namespace hf3fs::blob_kv
