#pragma once

#include <chrono>
#include <folly/experimental/coro/SharedLock.h>
#include <folly/experimental/coro/SharedMutex.h>
#include <optional>

#include "common/utils/Coroutine.h"
#include "common/utils/NameWrapper.h"

namespace hf3fs {
namespace detail {
template <typename Guard, typename T>
class CoLockGuard {
 public:
  CoLockGuard(Guard &&guard, T &obj)
      : guard_(std::move(guard)),
        obj_(obj) {}

  T *operator->() { return &obj_; }

  T &operator*() { return obj_; }

 private:
  Guard guard_;
  T &obj_;
};

template <typename T>
using CoExclusiveLockGuard = CoLockGuard<std::unique_lock<folly::coro::SharedMutex>, T>;

template <typename T>
using CoSharedLockGuard = CoLockGuard<folly::coro::SharedLock<folly::coro::SharedMutex>, const T>;

// Monitored variant: wraps an inner CoLockGuard and records lock-hold latency on destruction.
// RecordFn is a plain function pointer void(*)(nanoseconds) — the method name, lock type, and
// metric prefix are all baked into the pointer at compile time, so no runtime dispatch or map
// lookup is needed. Move semantics are trivial (set source pointer to nullptr).
template <typename InnerGuard>
class MonitoredCoLockGuard {
 public:
  using RecordFn = void (*)(std::chrono::nanoseconds /*latency*/);

  MonitoredCoLockGuard(InnerGuard &&inner, RecordFn recordFn)
      : inner_(std::move(inner)),
        recordFn_(recordFn),
        start_(std::chrono::steady_clock::now()) {}

  MonitoredCoLockGuard(MonitoredCoLockGuard &&other) noexcept
      : inner_(std::move(other.inner_)),
        recordFn_(other.recordFn_),
        start_(other.start_) {
    other.recordFn_ = nullptr;
  }

  MonitoredCoLockGuard &operator=(MonitoredCoLockGuard &&other) noexcept {
    if (this != &other) {
      report();
      inner_ = std::move(other.inner_);
      recordFn_ = other.recordFn_;
      start_ = other.start_;
      other.recordFn_ = nullptr;
    }
    return *this;
  }

  ~MonitoredCoLockGuard() { report(); }

  auto *operator->() { return inner_.operator->(); }
  auto &operator*() { return inner_.operator*(); }

 private:
  void report() {
    if (recordFn_) {
      recordFn_(std::chrono::steady_clock::now() - start_);
    }
  }

  InnerGuard inner_;
  RecordFn recordFn_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace detail

// CoroSynchronized: coroutine-friendly shared mutex wrapper.
//
// The optional RecordLatency template parameter enables lock-hold latency monitoring.
// It should be a class with a static method template:
//
//   template <NameWrapper Method, bool Exclusive>
//   static void record(std::chrono::nanoseconds latency);
//
// When provided, coLock<"Name">() / coSharedLock<"Name">() will call
// RecordLatency::record<"Name", true/false>(latency) on guard destruction,
// using compiler-generated magic statics — fully static, zero runtime locking.
//
// When omitted (default = void), the monitored overloads are still available
// but do nothing (RecordFn is nullptr).
template <typename T, typename RecordLatency = void>
class CoroSynchronized {
 public:
  using SharedLockPtr = detail::CoSharedLockGuard<T>;
  using LockPtr = detail::CoExclusiveLockGuard<T>;
  using MonitoredSharedLockPtr = detail::MonitoredCoLockGuard<SharedLockPtr>;
  using MonitoredLockPtr = detail::MonitoredCoLockGuard<LockPtr>;

  template <typename... Args>
  explicit CoroSynchronized(Args &&...args)
      : obj_(std::forward<Args>(args)...) {}

  CoTask<SharedLockPtr> coSharedLock() {
    auto lock = co_await sharedMu_.co_scoped_lock_shared();
    co_return SharedLockPtr(std::move(lock), obj_);
  }

  // Non-blocking, for code that cannot suspend; empty while a writer holds or awaits the lock.
  std::optional<SharedLockPtr> trySharedLock() {
    folly::coro::SharedLock<folly::coro::SharedMutex> lock(sharedMu_, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    return SharedLockPtr(std::move(lock), obj_);
  }

  CoTask<LockPtr> coLock() {
    auto lock = co_await sharedMu_.co_scoped_lock();
    co_return LockPtr(std::move(lock), obj_);
  }

  // Monitored overloads: track lock-hold duration per caller method.
  template <NameWrapper method>
  CoTask<MonitoredSharedLockPtr> coSharedLock() {
    auto lock = co_await sharedMu_.co_scoped_lock_shared();
    co_return MonitoredSharedLockPtr(SharedLockPtr(std::move(lock), obj_), getRecordFn<method, false>());
  }

  template <NameWrapper method>
  CoTask<MonitoredLockPtr> coLock() {
    auto lock = co_await sharedMu_.co_scoped_lock();
    co_return MonitoredLockPtr(LockPtr(std::move(lock), obj_), getRecordFn<method, true>());
  }

 private:
  template <NameWrapper method, bool exclusive>
  static constexpr typename MonitoredLockPtr::RecordFn getRecordFn() {
    if constexpr (std::is_void_v<RecordLatency>) {
      return nullptr;
    } else {
      return &RecordLatency::template record<method, exclusive>;
    }
  }

  folly::coro::SharedMutex sharedMu_;
  T obj_;
};
}  // namespace hf3fs
