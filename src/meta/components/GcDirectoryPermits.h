#pragma once

#include <cassert>
#include <cstddef>
#include <folly/experimental/coro/Baton.h>
#include <list>
#include <mutex>
#include <optional>
#include <utility>

#include "common/utils/Coroutine.h"

namespace hf3fs::meta::server {

// Owned by GcManager until all directory tasks and their child batches have joined.
class GcDirectoryPermits {
 public:
  class Permit {
   public:
    Permit(Permit &&other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)) {}
    Permit &operator=(Permit &&other) noexcept {
      if (this != &other) {
        if (owner_) owner_->release();
        owner_ = std::exchange(other.owner_, nullptr);
      }
      return *this;
    }
    ~Permit() {
      if (owner_) owner_->release();
    }

   private:
    friend class GcDirectoryPermits;
    explicit Permit(GcDirectoryPermits *owner)
        : owner_(owner) {}
    GcDirectoryPermits *owner_;
  };

  explicit GcDirectoryPermits(size_t limit)
      : limit_(limit) {}

  CoTask<std::optional<Permit>> acquireBase() {
    Waiter waiter;
    {
      std::lock_guard lock(mutex_);
      if (closed_) co_return std::nullopt;
      if (held_ < limit_) {
        ++held_;
        co_return Permit(this);
      }
      waiters_.push_back(&waiter);
    }
    co_await waiter.ready;
    if (waiter.granted) co_return Permit(this);
    co_return std::nullopt;
  }

  std::optional<Permit> tryBorrow() {
    std::lock_guard lock(mutex_);
    if (closed_ || held_ >= limit_) return std::nullopt;
    ++held_;
    return Permit(this);
  }

  // An advisory count of additional permits, for bounding the sample before borrowing.
  size_t available() const {
    std::lock_guard lock(mutex_);
    return !closed_ && held_ < limit_ ? limit_ - held_ : 0;
  }

  // Whether a directory task dispatched to the worker pool has not started yet. A base request
  // here needs no rotation: it receives the next permit a borrowed batch returns.
  bool queued() const {
    std::lock_guard lock(mutex_);
    return queued_;
  }
  // More permits are held than the current limit allows, after a hot shrink.
  bool overLimit() const {
    std::lock_guard lock(mutex_);
    return held_ > limit_;
  }
  void queueTask() {
    std::lock_guard lock(mutex_);
    ++queued_;
  }
  void startTask() {
    std::lock_guard lock(mutex_);
    assert(queued_);
    if (queued_) --queued_;
  }

  void resize(size_t limit) {
    std::list<Waiter *> wake;
    {
      std::lock_guard lock(mutex_);
      limit_ = limit;
      while (held_ < limit_ && !waiters_.empty()) {
        ++held_;
        waiters_.front()->granted = true;
        wake.splice(wake.end(), waiters_, waiters_.begin());
      }
    }
    for (auto *waiter : wake) waiter->ready.post();
  }

  void close() {
    std::list<Waiter *> wake;
    {
      std::lock_guard lock(mutex_);
      closed_ = true;
      wake.swap(waiters_);
    }
    for (auto *waiter : wake) waiter->ready.post();
  }

 private:
  struct Waiter {
    folly::coro::Baton ready;
    bool granted = false;
  };

  void release() {
    Waiter *next = nullptr;
    {
      std::lock_guard lock(mutex_);
      if (held_ > limit_ || waiters_.empty()) {
        --held_;
        return;
      }
      // Transfer the existing permit before unlocking. Borrowers cannot take it while
      // the waiting task is scheduled, and shrinking absorbs excess releases first.
      next = waiters_.front();
      waiters_.pop_front();
      next->granted = true;
    }
    next->ready.post();
  }

  mutable std::mutex mutex_;
  size_t limit_;
  size_t held_ = 0;
  size_t queued_ = 0;
  bool closed_ = false;
  std::list<Waiter *> waiters_;
};

}  // namespace hf3fs::meta::server
