#pragma once

#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <mutex>
#include <optional>

#include "common/app/ApplicationBase.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/PriorityUnboundedQueue.h"

namespace hf3fs {

/** Like CoroutinePool, but use PriorityUnboundedQueue in order to support tasks with priority. */
struct PriorityCoroutinePoolConfig : public ConfigBase<PriorityCoroutinePoolConfig> {
  CONFIG_HOT_UPDATED_ITEM(coroutines_num, 64u, ConfigCheckers::checkPositive);
  // unused, just for compatibility
  CONFIG_HOT_UPDATED_ITEM(queue_size, 1024u);
  CONFIG_HOT_UPDATED_ITEM(enable_work_stealing, false);
};

template <class Job, class Queue = PriorityUnboundedQueue<std::optional<Job>>>
class PriorityCoroutinePool {
 public:
  using Config = PriorityCoroutinePoolConfig;

  PriorityCoroutinePool(const Config &config)
      : config_(config) {}
  PriorityCoroutinePool(const Config &config, uint8_t numPriorities)
      : config_(config),
        queue_(numPriorities) {}
  ~PriorityCoroutinePool() { stopAndJoin(); }

  using Handler = std::function<CoTask<void>(Job job)>;
  Result<Void> start(Handler handler, CPUExecutorGroup &grp) {
    handler_ = std::move(handler);
    executorGroup_ = &grp;
    auto result = setCoroutinesNum(config_.coroutines_num());
    guard_ = config_.addCallbackGuard([this] { setCoroutinesNum(config_.coroutines_num()); });
    return result;
  }

  void stopAndJoin() {
    if (stopped_.test_and_set()) {
      XLOGF(DBG, "coroutines pool {} is already stopped.", fmt::ptr(this));
      return;
    }
    if (guard_) {
      // callbacks run under the config mutex, so after dismiss() returns no resize can be in
      // flight anymore
      guard_->dismiss();
    }
    // ask every worker to exit right after its current job: the sentinels take the urgent lane
    // ahead of all queued jobs, so the backlog is dropped instead of drained and a restart is
    // never delayed by it
    setCoroutinesNum(0);
    afterCoroutineStop();  // release the self token
    folly::coro::blockingWait(baton_);
    // jobs still in the queue will never run: drop them now so that destroying them (e.g.
    // breaking their promises) unblocks anyone waiting on results, instead of hanging until the
    // pool itself is destructed
    while (queue_.try_dequeue());
    XLOGF(INFO, "coroutines pool {} is stopped", fmt::ptr(this));
  }

  void enqueue(Job job, typename Queue::Priority priority) { queue_.addWithPriority(std::move(job), priority); }

  // resizes the pool. hot updates of config_.coroutines_num() arrive here via the callback
  // registered in start(), but only ConfigBase::update() fires config callbacks: owners holding
  // a standalone config copy must call this directly, set_coroutines_num() alone resizes nothing.
  Result<Void> setCoroutinesNum(uint32_t num) {
    auto lock = std::unique_lock(mutex_);
    if (num == coroutinesNum_) {
      return Void{};
    }
    XLOGF(INFO, "pool {} coroutines num {} -> {}", fmt::ptr(this), coroutinesNum_, num);
    queue_.setConcurrency(num);
    if (coroutinesNum_ < num) {
      for (; coroutinesNum_ < num; ++coroutinesNum_) {
        // count first so that currentRunning_ can never reach zero while a spawn is pending
        ++*currentRunning_.lock();
        run().scheduleOn(&executorGroup_->pickNext()).start();
      }
    } else {
      // ask the extra workers to exit; the urgent lane is ahead of all user jobs
      for (; coroutinesNum_ > num; --coroutinesNum_) {
        queue_.addUrgent(std::nullopt);
      }
    }
    return Void{};
  }

 private:
  CoTask<void> run() {
    SCOPE_EXIT { afterCoroutineStop(); };
    auto &&consumer = queue_.consumer();
    while (true) {
      auto result = co_await co_awaitTry(consumer.co_dequeue());
      if (UNLIKELY(result.hasException())) {
        XLOGF(ERR, "a coroutine in pool {} is stopped (exception: {})", fmt::ptr(this), result.exception().what());
        break;
      } else if (!result->has_value()) {
        XLOGF(DBG, "a coroutine in pool {} exits on sentinel", fmt::ptr(this));
        break;
      }
      // co_invoke because a handler that is not itself a coroutine can throw before there is a task to await
      auto handlerResult = co_await co_awaitTry(folly::coro::co_invoke(std::ref(handler_), std::move(**result)));
      consumer.complete();
      if (UNLIKELY(handlerResult.hasException())) {
        // keep the worker alive: losing it silently would desync coroutinesNum_ from the real
        // number of workers and break later resizes
        XLOGF(DFATAL, "pool {} handler has exception: {}", fmt::ptr(this), handlerResult.exception().what());
      }
    }
  }

  void afterCoroutineStop() {
    // the pool may be destructed as soon as stopAndJoin() is unblocked, so the post must happen
    // after the lock is released and must be the last member access; unlike DynamicCoroutinesPool
    // there is no owned-executor join() to keep the pool alive while a worker unwinds
    bool last;
    {
      auto guard = currentRunning_.lock();
      last = --*guard == 0;
    }
    if (last) {
      baton_.post();
    }
  }

  const Config &config_;
  Queue queue_;
  Handler handler_;
  CPUExecutorGroup *executorGroup_ = nullptr;
  std::mutex mutex_;
  uint32_t coroutinesNum_{0};
  // starts at 1: the extra self token is released in stopAndJoin, which also covers pools that
  // are destructed without ever being started
  folly::Synchronized<uint32_t, std::mutex> currentRunning_{1};
  folly::coro::Baton baton_;
  std::unique_ptr<ConfigCallbackGuard> guard_;
  std::atomic_flag stopped_{false};
};

}  // namespace hf3fs
