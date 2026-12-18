#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include "common/utils/BoundedQueue.h"
#include "common/utils/ConfigBase.h"
#include "storage/store/StorageTargets.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {

class UpdateWorker {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_ITEM(queue_size, 4096u);
    CONFIG_HOT_UPDATED_ITEM(num_threads, 32ul, ConfigCheckers::checkPositive);

    CONFIG_HOT_UPDATED_ITEM(write_db_max_batch_size, 64ul);
    CONFIG_DEPRECATED(persist_threads_per_disk, bg_num_threads);
    CONFIG_HOT_UPDATED_ITEM(commit_threads_per_disk, 2ul);
    CONFIG_HOT_UPDATED_ITEM(batch_commit_delay_time, 0_ms);
  };

  UpdateWorker(const Config &config)
      : config_(config),
        executors_(std::make_pair(config_.num_threads(), config_.num_threads()),
                   std::make_shared<folly::NamedThreadFactory>("Update")),
        commitExecutors_(std::make_pair(1, 1), std::make_shared<folly::NamedThreadFactory>("Commit")),
        guard_(config_.addCallbackGuard([&] { setThreadsNum(); })) {}
  ~UpdateWorker() { stopAndJoin(); }

  Result<Void> start(uint32_t numberOfDisks);
  void stopAndJoin();

  CoTask<void> enqueue(UpdateJob *job) {
    assert(job->target()->diskIndex() < queueVec_.size());
    if (job->metadataOp() == UpdateJob::MetadataOp::Persist || job->metadataOp() == UpdateJob::MetadataOp::Commit) {
      co_await commitQueueVec_[job->target()->diskIndex()]->co_enqueue(job);
    } else {
      co_await queueVec_[job->target()->diskIndex()]->co_enqueue(job);
    }
  }

 protected:
  using Queue = BoundedQueue<UpdateJob *>;
  void run(Queue &queue);

  void writeDB(Queue &queue);

  void setThreadsNum(bool stop = false);
  void setUpdateThreadsNum(bool stop = false);

  uint32_t getTargetUpdateThreadsNumPerDisk(bool stop) const;

  template <auto FUNC>
  void setExecutorThreadsNum(folly::CPUThreadPoolExecutor &executor,
                             std::vector<std::unique_ptr<Queue>> &queues,
                             uint32_t &currentThreadsNumPerDisk,
                             const uint32_t targetThreadsNumPerDisk) {
    auto &current = currentThreadsNumPerDisk;
    auto target = targetThreadsNumPerDisk;
    if (current == target) {
      return;
    } else if (current < target) {
      XLOGF(WARN, "increase threads num per disk {} -> {}", current, target);
      executor.setNumThreads(target * numberOfDisks_);
      for (auto t = current; t < target; ++t) {
        for (auto i = 0u; i < numberOfDisks_; ++i) {
          executor.add([this, &queue = *queues[i]] { (this->*FUNC)(queue); });
        }
      }
      current = target;
    } else {
      XLOGF(WARN, "decrease threads num per disk {} -> {}", current, target);
      for (auto t = current; t > target; --t) {
        for (auto i = 0u; i < numberOfDisks_; ++i) {
          queues[i]->enqueue(nullptr);
        }
      }
      current = target;
      executor.setNumThreads(std::max(1u, target * numberOfDisks_));
    }
  }

 private:
  ConstructLog<"storage::UpdateWorker"> constructLog_;
  const Config &config_;
  std::vector<std::unique_ptr<Queue>> queueVec_;
  folly::CPUThreadPoolExecutor executors_;
  std::atomic_flag stopped_;

  std::mutex threadsNumMutex_;
  uint32_t numberOfDisks_ = 0;
  uint32_t currentUpdateThreadsPerDisk_ = 0;

  uint32_t currentCommitThreadsPerDisk_ = 0;
  folly::CPUThreadPoolExecutor commitExecutors_;
  std::vector<std::unique_ptr<Queue>> commitQueueVec_;

  std::unique_ptr<ConfigCallbackGuard> guard_;
};

}  // namespace hf3fs::storage
