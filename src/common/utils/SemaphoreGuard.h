#pragma once

#include <folly/logging/xlog.h>

#include "Semaphore.h"

namespace hf3fs {
class SemaphoreGuard : public folly::NonCopyableNonMovable {
 public:
  SemaphoreGuard(Semaphore &semaphore)
      : semaphore_(semaphore),
        acquired_(false) {}

  ~SemaphoreGuard() { release(); }

  void release() {
    if (acquired_) {
      semaphore_.signal();
      acquired_ = false;
    }
  }

  void wait() {
    semaphore_.wait();
    acquired_ = true;
  }

  bool tryWait() {
    acquired_ = semaphore_.try_wait();
    return acquired_;
  }

  folly::coro::Task<void> coWait() {
    acquired_ = semaphore_.try_wait();
    if (acquired_) co_return;

    XLOGF(DBG5, "Cannot acquire semaphore {} right now, waiting", fmt::ptr(&semaphore_));
    co_await semaphore_.co_wait();
    acquired_ = true;
  }

  template <typename Duration>
  folly::coro::Task<bool> coTryWaitFor(Duration timeout) {
    acquired_ = semaphore_.try_wait();
    if (acquired_) co_return true;

    XLOGF(DBG5, "Cannot acquire semaphore {} right now, waiting with timeout", fmt::ptr(&semaphore_));
    acquired_ = co_await semaphore_.co_try_wait_for(timeout);
    co_return acquired_;
  }

 private:
  Semaphore &semaphore_;
  bool acquired_;
};
}  // namespace hf3fs
