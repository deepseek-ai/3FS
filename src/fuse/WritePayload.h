#pragma once

#include <cstddef>
#include <cstring>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/fibers/Semaphore.h>
#include <memory>
#include <optional>
#include <utility>

#include "common/monitor/Recorder.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Result.h"

namespace hf3fs::fuse {

// A FUSE WRITE payload, copied out of libfuse's receive buffer, which libfuse reuses once the write callback returns.
// A payload of at least io_bufs.write_pool_threshold goes into a registered buffer of the write pool: the buffer
// stays faulted in across writes, and the direct and virtual write paths hand it to storage without another copy.
// Smaller payloads are heap copies, as are large ones that find no free buffer and do not wait for one.
class WritePayload {
 public:
  // With waitWhenFull, a large payload waits on the calling thread while every pool buffer is in use; buffers come back
  // when queued writes finish, which never depends on this thread. It becomes a heap copy instead without
  // waitWhenFull, or when no waitLimit token is free: waitLimit caps how many threads wait at once. Fails if the
  // payload is larger than a pool buffer (max_buf_size, the negotiated max_write, which the kernel never exceeds), or,
  // with waitWhenFull, if a new buffer cannot be allocated and registered; without it, that too becomes a heap copy.
  static Result<WritePayload> copy(net::RDMABufPool &pool,
                                   size_t threshold,
                                   const char *data,
                                   size_t size,
                                   bool waitWhenFull = true,
                                   folly::fibers::Semaphore *waitLimit = nullptr) {
    static monitor::CountRecorder waits("fuse.write_payload.waits");
    static monitor::CountRecorder heapFallbacks("fuse.write_payload.heap_fallbacks");
    static monitor::CountRecorder waitLimitFallbacks("fuse.write_payload.wait_limit_fallbacks");
    if (size > pool.bufSize()) {
      return MAKE_ERROR_F(StatusCode::kInvalidArg, "write of {} bytes exceeds max_write {}", size, pool.bufSize());
    }
    if (size < threshold) {
      return heapCopy(data, size);
    }
    // nullopt: every buffer is in use, or a new one could not be allocated and registered.
    auto buffer = pool.tryAllocate();
    if (!buffer && waitWhenFull) {
      if (waitLimit && !waitLimit->try_wait()) {
        waitLimitFallbacks.addSample(1);
      } else {
        waits.addSample(1);
        auto waited = folly::coro::blockingWait(pool.allocate());
        if (waitLimit) waitLimit->signal();
        // allocate() returns an invalid buffer only when it cannot allocate and register a new one.
        if (!waited) {
          return makeError(StatusCode::kNotEnoughMemory, "cannot allocate a registered write payload buffer");
        }
        buffer = std::move(waited);
      }
    }
    if (!buffer) {
      heapFallbacks.addSample(1);
      return heapCopy(data, size);
    }
    std::memcpy(buffer->ptr(), data, size);
    WritePayload payload;
    payload.size_ = size;
    payload.registered_ = std::move(*buffer);
    return payload;
  }

  WritePayload(WritePayload &&) noexcept = default;
  WritePayload &operator=(WritePayload &&) noexcept = default;
  WritePayload(const WritePayload &) = delete;
  WritePayload &operator=(const WritePayload &) = delete;

  const char *data() const { return registered_ ? (const char *)registered_->ptr() : heap_.get(); }
  size_t size() const { return size_; }
  // The registered buffer holding the payload at its start, or nullptr for a heap copy.
  const net::RDMABuf *registered() const { return registered_ ? &*registered_ : nullptr; }

 private:
  WritePayload() = default;

  static WritePayload heapCopy(const char *data, size_t size) {
    WritePayload payload;
    payload.size_ = size;
    if (size) {
      payload.heap_.reset(new char[size]);
      std::memcpy(payload.heap_.get(), data, size);
    }
    return payload;
  }

  std::optional<net::RDMABuf> registered_;  // returns to its pool when destroyed
  std::unique_ptr<char[]> heap_;
  size_t size_ = 0;
};

}  // namespace hf3fs::fuse
