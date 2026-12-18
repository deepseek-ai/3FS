#pragma once

#include <atomic>
#include <chrono>
#include <folly/experimental/coro/Timeout.h>
#include <folly/experimental/symbolizer/Symbolizer.h>
#include <folly/fibers/Semaphore.h>
#include <folly/logging/xlog.h>

namespace hf3fs {

/* Semaphore with changeable effective capacity and fixed max capacity.
 * Reducing capacity never blocks: available tokens are reclaimed immediately and the
 * shortfall is recorded in deficit_, paid off as current holders signal(). Invariant:
 * tokens circulating in semaphore_ (available + held) == usableTokens_ + deficit_. */
class Semaphore : public folly::NonCopyableNonMovable {
 public:
  Semaphore(size_t usableTokens, size_t maxTokens = 4096)
      : semaphore_(maxTokens),
        maxTokens_(maxTokens),
        usableTokens_(std::min(usableTokens, maxTokens)) {
    XLOGF_IF(CRITICAL,
             usableTokens > maxTokens,
             "usableTokens {} > maxTokens {}, stack trace:\n{}",
             usableTokens,
             maxTokens,
             folly::symbolizer::getStackTraceStr());
    for (size_t i = usableTokens_; i < maxTokens_; i++) semaphore_.wait();
  }

  size_t getMaxTokens() const { return maxTokens_; }

  size_t getUsableTokens() const {
    std::scoped_lock<std::mutex> lock(usableTokensMutex_);
    return usableTokens_;
  }

  size_t getDeficit() const { return deficit_.load(std::memory_order_acquire); }

  void signal() {
    auto deficit = deficit_.load(std::memory_order_acquire);
    while (deficit > 0) {
      if (deficit_.compare_exchange_weak(deficit, deficit - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return;
      }
    }
    semaphore_.signal();
  }

  void wait() { semaphore_.wait(); }

  bool try_wait() { return semaphore_.try_wait(); }

  folly::coro::Task<void> co_wait() { return semaphore_.co_wait(); }

  template <typename Duration>
  folly::coro::Task<bool> co_try_wait_for(Duration timeout) {
    if (try_wait()) {
      co_return true;
    }
    auto timeoutUs = std::chrono::duration_cast<std::chrono::microseconds>(timeout);
    // timeoutNoDiscard is required here: plain folly::coro::timeout discards the result if
    // the timer fired, even when co_wait() had already been handed a token by a concurrent
    // signal(), which would leak that token permanently.
    auto result = co_await folly::coro::co_awaitTry(folly::coro::timeoutNoDiscard(semaphore_.co_wait(), timeoutUs));
    co_return !result.hasException();
  }

  void changeUsableTokens(size_t newUsableTokens) {
    std::scoped_lock<std::mutex> lock(usableTokensMutex_);
    newUsableTokens = std::min(newUsableTokens, maxTokens_);

    if (newUsableTokens < usableTokens_) {
      size_t need = usableTokens_ - newUsableTokens;
      size_t reclaimed = 0;
      while (reclaimed < need && semaphore_.try_wait()) reclaimed++;
      if (reclaimed < need) deficit_.fetch_add(need - reclaimed, std::memory_order_acq_rel);
    } else if (newUsableTokens > usableTokens_) {
      size_t grow = newUsableTokens - usableTokens_;
      auto deficit = deficit_.load(std::memory_order_acquire);
      while (grow > 0 && deficit > 0) {
        const size_t pay = std::min(deficit, grow);
        if (deficit_.compare_exchange_weak(deficit,
                                           deficit - pay,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
          grow -= pay;
          deficit -= pay;
        }
      }
      for (size_t i = 0; i < grow; i++) semaphore_.signal();
    }

    XLOGF(WARN,
          "Updated usableTokens from {} to {}, outstanding deficit {}",
          usableTokens_,
          newUsableTokens,
          deficit_.load(std::memory_order_acquire));
    usableTokens_ = newUsableTokens;
  }

 private:
  folly::fibers::Semaphore semaphore_;
  const size_t maxTokens_;
  size_t usableTokens_;
  std::atomic<size_t> deficit_{0};
  mutable std::mutex usableTokensMutex_;
};
}  // namespace hf3fs
