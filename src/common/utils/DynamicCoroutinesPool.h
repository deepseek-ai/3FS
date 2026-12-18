#pragma once

#include <atomic>
#include <folly/Function.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/utils/BoundedQueue.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"

namespace hf3fs {

class DynamicCoroutinesPool {
 public:
  class UidRuleConfig : public ConfigBase<UidRuleConfig> {
    static bool validRatio(double value) { return value >= 0.0 && value <= 1.0; }

    // A selector with two endpoints covers [begin, end).
    CONFIG_ITEM(uid_range, std::vector<int64_t>{});
    CONFIG_ITEM(uids, std::set<int64_t>{});
    CONFIG_ITEM(coroutine_ratio, 1.0, validRatio);
    CONFIG_ITEM(queue_ratio, 1.0, validRatio);
    CONFIG_ITEM(reserved_coroutine_ratio, 0.0, validRatio);
  };

  class UidQosConfig : public ConfigBase<UidQosConfig> {
    static bool validRules(const std::vector<UidRuleConfig> &rules);

    CONFIG_ITEM(enabled, false);
    // The last matching rule supplies all three ratios.
    CONFIG_HOT_UPDATED_ITEM(rules, std::vector<UidRuleConfig>{}, validRules);
  };

  class Config : public ConfigBase<Config> {
    CONFIG_ITEM(queue_size, 1024u);
    CONFIG_HOT_UPDATED_ITEM(threads_num, 8ul, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(coroutines_num, 64u, ConfigCheckers::checkPositive);
    CONFIG_OBJ(uid_qos, UidQosConfig);
  };

  enum class KeyedDiscardReason { kExpired, kStopped, kUidDisabled, kUidFull };
  enum class KeyedEnqueueResult { kEnqueued, kUidDisabled, kUidFull, kPoolFull, kExpired, kStopped };
  struct KeyedRequest {
    uint32_t uid;
    std::optional<RelativeTime> deadline;
    // Called once for an accepted job discarded before dispatch. Can run on an enqueuing thread, a pool
    // executor or the timer thread.
    folly::Function<void(KeyedDiscardReason)> onDiscard;
    // The owner sets this before discarding its pending jobs and keeps it alive until they drain.
    const std::atomic<bool> *ownerStopped{};
  };

  DynamicCoroutinesPool(const Config &config,
                        std::string_view name = "pool",
                        uint32_t executorShards = 1,
                        bool bindNuma = false,
                        uint32_t reserveUnkeyed = 0);

  ~DynamicCoroutinesPool();

  Result<Void> start();

  Result<Void> stopAndJoin();

  uint32_t capacity() const { return config_.coroutines_num(); }
  uint32_t queueCapacity() const { return config_.queue_size(); }

  bool keyedQueueEnabled() const { return keyedQueue_ != nullptr; }
  uint32_t keyedPending() const;
  void stopKeyedAdmission();
  folly::Function<void()> makeKeyedOwnerStopper(const std::atomic<bool> &ownerStopped) const;
  KeyedEnqueueResult tryEnqueueKeyed(CoTask<void> &&task, KeyedRequest request);

  void enqueue(CoTask<void> &&task);

  bool tryEnqueue(CoTask<void> &&task);

  /// Enqueue with backpressure: when the bounded queue is full, suspend the
  /// caller until a slot frees up instead of dropping the task like
  /// tryEnqueue(). The wait honours the caller's cancellation token.
  CoTask<void> coEnqueue(CoTask<void> &&task);

 protected:
  Result<Void> setCoroutinesNum(uint32_t num);

  CoTask<void> run();

  void afterCoroutineStop();

 private:
  struct KeyedQueue;

  const Config &config_;
  BoundedQueue<std::unique_ptr<CoTask<void>>> queue_;

  std::mutex mutex_;
  std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> executors_;
  monitor::Recorder::TagRef<monitor::ValueRecorder> coroutinesNumRecorder_;
  std::string name_;
  std::shared_ptr<KeyedQueue> keyedQueue_;

  std::atomic<bool> stopped_{false};
  folly::coro::Baton baton_;
  uint32_t coroutinesNum_{};
  folly::Synchronized<uint32_t, std::mutex> currentRunning_{1};
  std::unique_ptr<ConfigCallbackGuard> guard_;
  std::unique_ptr<ConfigCallbackGuard> uidQosGuard_;
};

}  // namespace hf3fs
