#include "CPUExecutorGroup.h"

#include <folly/executors/task_queue/UnboundedBlockingQueue.h>
#include <folly/logging/xlog.h>

#include "common/utils/NumaThreadFactory.h"
#include "common/utils/SimpleSemaphore.h"
#include "common/utils/StringUtils.h"
#include "common/utils/WorkStealingBlockingQueue.h"

namespace hf3fs {
namespace {

using Task = folly::CPUThreadPoolExecutor::CPUTask;

auto isEndTask = [](const Task &task) { return task.poison; };
using EndTaskPredicate = std::decay_t<decltype(isEndTask)>;

template <template <typename, typename> typename QueueTemplate, typename... QueueArgs>
std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>>
createExecutors(std::shared_ptr<folly::ThreadFactory> threadFactory, size_t count, QueueArgs &&...queueArgs) {
  std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> executors;
  executors.reserve(count);

  using Queue = QueueTemplate<Task, EndTaskPredicate>;

  auto sharedState = std::make_shared<typename Queue::SharedState>(count, std::forward<QueueArgs>(queueArgs)...);
  auto pair = std::make_pair(1U, 1U);

  for (size_t i = 0; i < count; ++i) {
    auto queue = std::make_unique<Queue>(sharedState, i, isEndTask);
    auto executor = std::make_unique<folly::CPUThreadPoolExecutor>(pair, std::move(queue), threadFactory);
    executors.push_back(std::move(executor));
  }
  return executors;
};

template <typename Semaphore = SimpleSemaphore>
std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> createGroupWaitingExecutors(
    std::shared_ptr<folly::ThreadFactory> threadFactory,
    size_t threadCount,
    size_t groupSize,
    const typename Semaphore::Options &options = {}) {
  std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> executors;
  for (size_t i = 0; i < threadCount / groupSize; ++i) {
    executors.push_back(std::make_unique<folly::CPUThreadPoolExecutor>(
        std::make_pair(groupSize, groupSize),
        std::make_unique<folly::UnboundedBlockingQueue<Task, Semaphore>>(options),
        threadFactory));
  }
  return executors;
}

uint32_t threadGroupSize(CPUExecutorGroup::ExecutorStrategy strategy) {
  using enum CPUExecutorGroup::ExecutorStrategy;
  switch (strategy) {
    case GROUP_WAITING_4:
    case GROUP_4_LIFO_THROTTLED:
      return 4;
    case GROUP_WAITING_8:
    case GROUP_8_LIFO_THROTTLED:
      return 8;
    default:
      return 1;
  }
}

std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> createShardExecutors(
    uint32_t threadCount,
    CPUExecutorGroup::ExecutorStrategy executorStrategy,
    std::shared_ptr<folly::ThreadFactory> factory,
    std::optional<Duration> wakeUpInterval,
    std::optional<Duration> spinMax) {
  std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> executors;
  ConfigurableThrottledLifoSem::Options throttledOptions;
  if (wakeUpInterval) throttledOptions.semaphore.wakeUpInterval = *wakeUpInterval;
  if (spinMax) throttledOptions.wait.spin_max(*spinMax);
  using enum CPUExecutorGroup::ExecutorStrategy;
  switch (executorStrategy) {
    case SHARED_QUEUE:
      executors.push_back(
          std::make_unique<folly::CPUThreadPoolExecutor>(std::make_pair(threadCount, threadCount), std::move(factory)));
      break;
    case SHARED_QUEUE_THROTTLED:
      if (spinMax) {
        executors.push_back(std::make_unique<folly::CPUThreadPoolExecutor>(
            std::make_pair(threadCount, threadCount),
            std::make_unique<folly::UnboundedBlockingQueue<Task, ConfigurableThrottledLifoSem>>(throttledOptions),
            std::move(factory)));
        break;
      }
      executors.push_back(std::make_unique<folly::CPUThreadPoolExecutor>(
          std::make_pair(threadCount, threadCount),
          wakeUpInterval ? folly::CPUThreadPoolExecutor::makeThrottledLifoSemQueue(*wakeUpInterval)
                         : folly::CPUThreadPoolExecutor::makeThrottledLifoSemQueue(),
          std::move(factory)));
      break;
    case SHARED_NOTHING:
      executors = createExecutors<SharedNothingBlockingQueue>(std::move(factory), threadCount);
      break;
    case SHARED_NOTHING_LIFO_THROTTLED:
      executors =
          createExecutors<ThrottledSharedNothingBlockingQueue>(std::move(factory), threadCount, throttledOptions);
      break;
    case WORK_STEALING:
      executors = createExecutors<WorkStealingBlockingQueue>(std::move(factory), threadCount);
      break;
    case ROUND_ROBIN:
      executors = createExecutors<RoundRobinBlockingQueue>(std::move(factory), threadCount);
      break;
    case GROUP_WAITING_4:
      executors = createGroupWaitingExecutors(std::move(factory), threadCount, 4);
      break;
    case GROUP_4_LIFO_THROTTLED:
      executors = createGroupWaitingExecutors<ConfigurableThrottledLifoSem>(std::move(factory),
                                                                            threadCount,
                                                                            4,
                                                                            throttledOptions);
      break;
    case GROUP_WAITING_8:
      executors = createGroupWaitingExecutors(std::move(factory), threadCount, 8);
      break;
    case GROUP_8_LIFO_THROTTLED:
      executors = createGroupWaitingExecutors<ConfigurableThrottledLifoSem>(std::move(factory),
                                                                            threadCount,
                                                                            8,
                                                                            throttledOptions);
      break;
  }
  return executors;
}
}  // namespace

Result<Void> CPUExecutorGroup::validateShardCount(uint32_t threadCount,
                                                  ExecutorStrategy strategy,
                                                  uint32_t shardCount) {
  auto groupSize = threadGroupSize(strategy);
  // Validate before creating thread factories or executors, including a single shard.
  if (threadCount % groupSize != 0) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("{} requires threadCount ({}) to be a multiple of {}",
                                 magic_enum::enum_name(strategy),
                                 threadCount,
                                 groupSize));
  }
  if (shardCount == 1) {
    return Void{};
  }
  if (shardCount == 0 || threadCount / groupSize < shardCount) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("cannot split {} threads into {} shards with thread group size {}",
                                 threadCount,
                                 shardCount,
                                 groupSize));
  }
  return Void{};
}

CPUExecutorGroup::CPUExecutorGroup(uint32_t threadCount,
                                   std::string name,
                                   ExecutorStrategy executorStrategy,
                                   std::shared_ptr<folly::ThreadFactory> threadFactory,
                                   uint32_t shardCount,
                                   bool bindNuma,
                                   std::optional<Duration> wakeUpInterval,
                                   std::optional<Duration> spinMax)
    : name_(std::move(name)),
      strategy_(executorStrategy) {
  if (wakeUpInterval && wakeUpInterval->count() < 0) {
    throw StatusException(Status(StatusCode::kInvalidArg, "wakeUpInterval must be non-negative"));
  }
  if (spinMax && spinMax->count() < 0) {
    throw StatusException(Status(StatusCode::kInvalidArg, "spinMax must be non-negative"));
  }
  auto valid = validateShardCount(threadCount, strategy_, shardCount);
  if (!valid) {
    throw StatusException(valid.error());
  }
  auto factory = threadFactory ? std::move(threadFactory) : std::make_shared<folly::NamedThreadFactory>(name_);
  auto factories = bindNuma ? createNumaThreadFactories(name_, shardCount, factory)
                            : std::vector<std::shared_ptr<folly::ThreadFactory>>(shardCount, factory);
  auto groupSize = threadGroupSize(strategy_);
  // Keep GROUP_WAITING groups intact, including when the division is uneven.
  auto groups = threadCount / groupSize;
  for (uint32_t i = 0; i < shardCount; ++i) {
    auto threads = shardCount == 1 ? threadCount : (groups / shardCount + (i < groups % shardCount)) * groupSize;
    auto executors = createShardExecutors(threads, strategy_, factories[i], wakeUpInterval, spinMax);
    for (auto &executor : executors) {
      executors_.push_back(std::move(executor));
    }
  }
}

CPUExecutorGroup::~CPUExecutorGroup() { join(); }

folly::CPUThreadPoolExecutor &CPUExecutorGroup::randomPick() const {
  auto pos = folly::Random::rand32(size());
  return get(pos);
};

folly::CPUThreadPoolExecutor &CPUExecutorGroup::pickNextFree() const {
  if (size() == 1) {
    return get(0);
  }
  auto start = next_.fetch_add(1, std::memory_order_acq_rel);
  auto probeSize = std::min(size(), 4UL);
  auto minPos = size() + 1;
  auto minSize = std::numeric_limits<size_t>::max();
  for (size_t i = 0; i < probeSize; ++i) {
    auto pos = (start + i) % size();
    auto queueSize = get(pos).getTaskQueueSize();
    if (queueSize == 0) {
      // Nothing beats an empty queue and ties keep the first probe, so the pick is the same: skip the remaining
      // probes, each of which reads a contended queue counter.
      return get(pos);
    }
    if (queueSize < minSize) {
      minSize = queueSize;
      minPos = pos;
    }
  }
  return get(minPos);
}

void CPUExecutorGroup::join() {
  XLOGF(DBG, "CPUExecutorGroup {} start join", fmt::ptr(this));

  for (auto &executor : executors_) {
    XLOGF(DBG, "CPUExecutorGroup {} join executor {} ...", fmt::ptr(this), fmt::ptr(executor.get()));
    executor->join();
    XLOGF(DBG, "CPUExecutorGroup {} join executor {} done", fmt::ptr(this), fmt::ptr(executor.get()));
  }
  XLOGF(DBG, "CPUExecutorGroup {} join done", fmt::ptr(this));
}

folly::ThreadPoolExecutor::PoolStats CPUExecutorGroup::getPoolStats() const {
  auto total = folly::ThreadPoolExecutor::PoolStats{};
  for (const auto &e : getAll()) {
    auto stats = e->getPoolStats();
    total.threadCount += stats.threadCount;
    total.idleThreadCount += stats.idleThreadCount;
    total.activeThreadCount += stats.activeThreadCount;
    total.pendingTaskCount += stats.pendingTaskCount;
    total.totalTaskCount += stats.totalTaskCount;
    total.maxIdleTime = std::max(total.maxIdleTime, stats.maxIdleTime);
  }
  return total;
}
}  // namespace hf3fs
