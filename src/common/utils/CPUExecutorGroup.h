#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/thread_factory/ThreadFactory.h>
#include <folly/lang/Align.h>

#include "common/utils/ConfigBase.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/Duration.h"

namespace hf3fs {
class CPUExecutorGroup {
 public:
  enum class ExecutorStrategy {
    SHARED_QUEUE,            // fallback to CPUThreadPoolExecutor
    SHARED_QUEUE_THROTTLED,  // shared queue with ThrottledLifoSem to avoid thundering wakeups
    SHARED_NOTHING,
    WORK_STEALING,
    ROUND_ROBIN,
    GROUP_WAITING_4,
    GROUP_WAITING_8,
    // Same queue topology as the corresponding strategy, with ThrottledLifoSem.
    // Uses Folly defaults unless wakeUpInterval/spinMax is configured. A single-worker queue has no
    // inter-worker wakeup chain; it still benefits from the semaphore fast path.
    SHARED_NOTHING_LIFO_THROTTLED,
    GROUP_4_LIFO_THROTTLED,
    GROUP_8_LIFO_THROTTLED,
  };

  struct Config : public ConfigBase<Config> {
    CONFIG_ITEM(threadCount, 32);
    CONFIG_ITEM(strategy, ExecutorStrategy::ROUND_ROBIN);
    // Applies only to ThrottledLifoSem strategies; unset preserves Folly defaults.
    CONFIG_ITEM(wakeUpInterval, std::optional<Duration>{}, [](const auto &value) {
      return !value || value->count() >= 0;
    });
    CONFIG_ITEM(spinMax, std::optional<Duration>{}, [](const auto &value) { return !value || value->count() >= 0; });
  };

  CPUExecutorGroup(uint32_t threadCount,
                   std::string name,
                   ExecutorStrategy executorStrategy = ExecutorStrategy::SHARED_QUEUE,
                   std::shared_ptr<folly::ThreadFactory> threadFactory = nullptr,
                   uint32_t shardCount = 1,
                   bool bindNuma = false,
                   std::optional<Duration> wakeUpInterval = std::nullopt,
                   std::optional<Duration> spinMax = std::nullopt);

  // Partition the thread budget into independent queue groups, preserving each strategy within a shard.
  static Result<Void> validateShardCount(uint32_t threadCount, ExecutorStrategy strategy, uint32_t shardCount);

  CPUExecutorGroup(std::string name,
                   const Config &config,
                   std::shared_ptr<folly::ThreadFactory> threadFactory = nullptr)
      : CPUExecutorGroup(config.threadCount(),
                         std::move(name),
                         config.strategy(),
                         std::move(threadFactory),
                         1,
                         false,
                         config.wakeUpInterval(),
                         config.spinMax()) {}

  ~CPUExecutorGroup();

  folly::CPUThreadPoolExecutor &get(size_t i) const { return *executors_[i]; };

  folly::CPUThreadPoolExecutor &randomPick() const;

  folly::CPUThreadPoolExecutor &pickNext() const {
    auto pos = next_.fetch_add(1, std::memory_order_acq_rel);
    return get(pos % size());
  }

  folly::CPUThreadPoolExecutor &pickNextFree() const;

  size_t size() const { return executors_.size(); }

  void join();

  auto &getAll() { return executors_; }
  auto &getAll() const { return executors_; }

  const std::string &getName() const { return name_; }
  ExecutorStrategy getStrategy() const { return strategy_; }
  folly::ThreadPoolExecutor::PoolStats getPoolStats() const;

 private:
  ConstructLog<"CPUExecutorGroup"> constructLog_;
  const std::string name_;
  const ExecutorStrategy strategy_;
  std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> executors_;
  // Written by every pick: keep it off the line holding executors_, which every pick reads.
  alignas(folly::hardware_destructive_interference_size) mutable std::atomic<size_t> next_{0};
};
}  // namespace hf3fs
