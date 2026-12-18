#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <folly/experimental/coro/Task.h>
#include <folly/fibers/Semaphore.h>
#include <mutex>
#include <optional>
#include <utility>

namespace hf3fs::meta::server {

struct GcWorkerPriority {
  enum Lane : int8_t { kXLarge, kLarge, kMedium, kBlob, kSmall, kCount };
};

// Guarantee running slots while capacity allows; for very small pools guarantee starts
// instead. In both cases idle reservations go to the highest-priority queued work.
template <class Job>
class GcWorkerQueue {
 public:
  using Priority = GcWorkerPriority::Lane;

  void addWithPriority(Job job, Priority priority) {
    {
      std::lock_guard lock(mutex_);
      queues_[priority].push_back(std::move(job));
    }
    available_.signal();
  }

  // The pool uses a null job to retire a worker on shrink or stop.
  void addUrgent(std::nullopt_t) {
    {
      std::lock_guard lock(mutex_);
      ++retirements_;
    }
    available_.signal();
  }

  void setConcurrency(uint32_t concurrency) {
    std::lock_guard lock(mutex_);
    floor_ = concurrency < P::kCount ? 0u : std::max(1u, concurrency / 8);
  }

  // One consumer per worker coroutine. A dispatched job counts until its handler finishes.
  struct Consumer {
    GcWorkerQueue &queue;
    size_t lane = 0;

    folly::coro::Task<std::optional<Job>> co_dequeue() {
      co_await queue.available_.co_wait();
      co_return queue.pop(&lane);
    }

    void complete() {
      std::lock_guard lock(queue.mutex_);
      --queue.running_[lane];
    }
  };
  Consumer consumer() { return Consumer{*this}; }

  bool try_dequeue() {
    if (!available_.try_wait()) return false;
    pop(nullptr);
    return true;
  }

 private:
  using P = GcWorkerPriority;

  size_t highestPriority() {
    if (!queues_[P::kXLarge].empty()) return P::kXLarge;
    if (!queues_[P::kLarge].empty()) return P::kLarge;
    // Blob tombstones previously shared medium priority. Split their reservations,
    // and alternate surplus starts while both are queued at this priority.
    if (!queues_[P::kMedium].empty() && !queues_[P::kBlob].empty()) {
      const auto lane = preferBlob_ ? P::kBlob : P::kMedium;
      preferBlob_ = !preferBlob_;
      return lane;
    }
    if (!queues_[P::kMedium].empty()) return P::kMedium;
    if (!queues_[P::kBlob].empty()) return P::kBlob;
    return P::kSmall;
  }

  size_t selectLane() {
    if (floor_) {
      for (size_t i = 0; i < P::kCount; ++i) {
        const auto lane = (nextLane_ + i) % P::kCount;
        if (running_[lane] < floor_ && !queues_[lane].empty()) {
          nextLane_ = (lane + 1) % P::kCount;
          return lane;
        }
      }
      return highestPriority();
    }
    // Fewer workers than lanes: alternate priority and round-robin reservations.
    const auto turn = smallPoolTurn_;
    smallPoolTurn_ = (turn + 1) % (2 * P::kCount);
    const auto reserved = turn / 2;
    return turn % 2 && !queues_[reserved].empty() ? reserved : highestPriority();
  }

  std::optional<Job> pop(size_t *runningLane) {
    std::lock_guard lock(mutex_);
    if (retirements_) {
      --retirements_;
      return std::nullopt;
    }
    const auto lane = selectLane();
    if (runningLane) {
      *runningLane = lane;
      ++running_[lane];
    }
    auto &queue = queues_[lane];
    auto job = std::move(queue.front());
    queue.pop_front();
    return job;
  }

  folly::fibers::Semaphore available_{0};
  std::mutex mutex_;
  std::array<std::deque<Job>, P::kCount> queues_;
  std::array<size_t, P::kCount> running_{};
  size_t floor_ = 0;
  size_t retirements_ = 0;
  size_t nextLane_ = 0;
  size_t smallPoolTurn_ = 0;
  bool preferBlob_ = false;
};

}  // namespace hf3fs::meta::server
