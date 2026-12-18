#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <vector>

namespace hf3fs::fuse {
// Failed sends retain their poll handle and retry with capped exponential backoff.
class IoRingPollSession : public std::enable_shared_from_this<IoRingPollSession> {
 public:
  using Notify = std::function<int()>;

  ~IoRingPollSession() { close(); }

  Notify subscribe(Notify send) {
    auto pending = std::make_shared<Pending>(std::move(send));
    return [session = shared_from_this(), pending] { return session->notify(pending); };
  }

  void close() {
    std::call_once(closed_, [&] {
      {
        std::unique_lock lock(mutex_);
        active_ = false;
      }
      {
        std::lock_guard lock(retryMutex_);
        stopping_ = true;
      }
      retryCv_.notify_all();
      if (worker_.joinable()) worker_.join();
      retries_.clear();
    });
  }

 private:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kInitialRetryDelay = std::chrono::milliseconds(10);
  static constexpr auto kMaxRetryDelay = std::chrono::milliseconds(1000);

  struct Pending {
    explicit Pending(Notify send)
        : send(std::move(send)) {}
    std::mutex mutex;
    Notify send;
    bool queued = false;
    Clock::time_point retryAt{};
    std::chrono::milliseconds retryDelay{kInitialRetryDelay};
  };

  int notify(const std::shared_ptr<Pending> &pending, bool retry = false) {
    std::shared_lock lock(mutex_);
    std::lock_guard pendingLock(pending->mutex);
    if (retry) pending->queued = false;
    if (!active_ || !pending->send) {
      pending->send = {};
      return 0;
    }
    // Only the scheduled retry may bypass this gate. New completions must not
    // turn a failed notification back into an unbounded completion-rate retry.
    if (!retry && pending->queued) return -EAGAIN;
    auto result = pending->send();
    if (result == 0) {
      pending->send = {};
      pending->queued = false;
      pending->retryDelay = kInitialRetryDelay;
    } else if (!pending->queued) {
      auto now = Clock::now();
      std::lock_guard retryLock(retryMutex_);
      pending->retryAt = now + pending->retryDelay;
      retries_.emplace(pending->retryAt, pending);
      pending->retryDelay = std::min(pending->retryDelay * 2, kMaxRetryDelay);
      pending->queued = true;
      // One lazily started retry worker per mount, never one per IOR.
      if (!worker_.joinable()) worker_ = std::thread([this] { retryLoop(); });
      retryCv_.notify_one();
    }
    return result;
  }

  void retryLoop() {
    std::unique_lock lock(retryMutex_);
    while (true) {
      while (!stopping_ && retries_.empty()) retryCv_.wait(lock);
      if (stopping_) return;

      auto now = Clock::now();
      auto next = retries_.begin()->first;
      if (next > now) {
        retryCv_.wait_until(lock, next);
        continue;
      }

      std::vector<std::weak_ptr<Pending>> retries;
      while (!retries_.empty() && retries_.begin()->first <= now) {
        retries.push_back(std::move(retries_.begin()->second));
        retries_.erase(retries_.begin());
      }
      lock.unlock();
      for (auto &weak : retries) {
        // Detach/re-registration cancels retries by releasing the subscription.
        if (auto pending = weak.lock()) notify(pending, true);
      }
      lock.lock();
    }
  }

  std::shared_mutex mutex_;
  bool active_ = true;
  std::once_flag closed_;
  std::mutex retryMutex_;
  std::condition_variable retryCv_;
  bool stopping_ = false;
  std::multimap<Clock::time_point, std::weak_ptr<Pending>> retries_;
  std::thread worker_;
};

// One poll descriptor per ring; dup/epoll share that descriptor's subscription.
class IoRingPoll {
 public:
  bool attach() {
    std::lock_guard lock(mutex_);
    if (attached_ || stopped_) return false;
    attached_ = true;
    return true;
  }

  void detach() {
    std::lock_guard lock(mutex_);
    attached_ = false;
    ++generation_;
    armed_.store(false);
    notify_ = {};
  }

  template <typename Ready>
  unsigned poll(std::function<int()> notify, Ready &&ready) {
    std::lock_guard lock(mutex_);
    if (stopped_ || !attached_) return POLLERR | POLLHUP;
    if (notify) {
      notify_ = std::move(notify);
      ++generation_;
      armed_.store(true);
    }
    // Register before checking the CQ; publication either sees the registration
    // or is already visible in this check.
    return ready() ? POLLIN | POLLRDNORM : 0;
  }

  void publish() {
    if (!armed_.load()) return;
    std::function<int()> notify;
    uint64_t generation;
    {
      std::lock_guard lock(mutex_);
      if (!armed_.load()) return;
      notify = notify_;
      generation = generation_;
      armed_.store(false);
    }
    if (!notify) return;
    auto result = notify();
    std::lock_guard lock(mutex_);
    if (generation != generation_) return;
    if (result == 0) {
      notify_ = {};
    } else {
      // The session also retries without another publish. Retain its weakly
      // queued subscription until success, replacement or detach.
      armed_.store(true);
    }
  }

  void shutdown() {
    {
      std::lock_guard lock(mutex_);
      if (stopped_) return;
      stopped_ = true;
    }
    publish();
  }

 private:
  std::atomic<bool> armed_{false};
  std::mutex mutex_;
  bool attached_ = false;
  bool stopped_ = false;
  uint64_t generation_ = 0;
  std::function<int()> notify_;
};
}  // namespace hf3fs::fuse
