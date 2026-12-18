#include "storage/update/UpdateWorker.h"

namespace hf3fs::storage {

Result<Void> UpdateWorker::start(uint32_t numberOfDisks) {
  numberOfDisks_ = numberOfDisks;

  queueVec_.reserve(numberOfDisks);
  for (auto i = 0u; i < numberOfDisks; ++i) {
    queueVec_.emplace_back(std::make_unique<Queue>(config_.queue_size()));
  }

  commitQueueVec_.reserve(numberOfDisks);
  for (auto i = 0u; i < numberOfDisks; ++i) {
    commitQueueVec_.emplace_back(std::make_unique<Queue>(config_.queue_size()));
  }

  setThreadsNum();
  return Void{};
}

void UpdateWorker::stopAndJoin() {
  if (stopped_.test_and_set()) {
    return;
  }

  setThreadsNum(true);
  executors_.join();
  commitExecutors_.stop();
}

void UpdateWorker::run(Queue &queue) {
  while (true) {
    auto job = queue.dequeue();
    if (UNLIKELY(job == nullptr)) {
      XLOGF(DBG, "Storage worker {} stop...", fmt::ptr(this));
      break;
    }

    if (job->metadataOp() == UpdateJob::MetadataOp::Discard) {
      job->target()->discardChunks(*job);
    } else {
      job->target()->updateChunk(*job);
    }
  }
}

void UpdateWorker::writeDB(Queue &queue) {
  bool stop = false;
  std::array<UpdateJob *, 256> jobs;
  while (!stop) {
    auto job = queue.dequeue();
    if (UNLIKELY(job == nullptr)) {
      stop = true;
      break;
    }
    jobs[0] = job;

    size_t count = 1;
    bool waitForNextItem = true;
    size_t limit = std::min(jobs.size(), config_.write_db_max_batch_size());
    for (; count < limit; ++count) {
      auto item = queue.try_dequeue();
      auto waitTime = config_.batch_commit_delay_time();
      if (waitForNextItem && !item && waitTime != 0_ms) {
        std::this_thread::sleep_for(waitTime);
        item = queue.try_dequeue();  // try one more time.
        waitForNextItem = false;
      }
      if (!item) {
        break;
      }
      if (auto job = item.value()) {
        jobs[count] = job;
      } else {
        stop = true;
        break;
      }
    }

    job->target()->commitChunks(std::span<UpdateJob *>(jobs.data(), count));
  }
}

void UpdateWorker::setThreadsNum(bool stop /* = false */) {
  auto lock = std::unique_lock(threadsNumMutex_);
  if (numberOfDisks_ == 0) {
    return;
  }

  setUpdateThreadsNum(stop);

  setExecutorThreadsNum<&UpdateWorker::writeDB>(commitExecutors_,
                                                commitQueueVec_,
                                                currentCommitThreadsPerDisk_,
                                                stop ? 0 : config_.commit_threads_per_disk());
}

void UpdateWorker::setUpdateThreadsNum(bool stop /* = false */) {
  auto targetThreadsNumPerDisk = getTargetUpdateThreadsNumPerDisk(stop);
  setExecutorThreadsNum<&UpdateWorker::run>(executors_,
                                            queueVec_,
                                            currentUpdateThreadsPerDisk_,
                                            targetThreadsNumPerDisk);
}

uint32_t UpdateWorker::getTargetUpdateThreadsNumPerDisk(bool stop) const {
  if (stop || numberOfDisks_ == 0) {
    return 0;
  }

  auto numThreads = static_cast<uint32_t>(config_.num_threads());
  return (numThreads + numberOfDisks_ - 1) / numberOfDisks_;
}

}  // namespace hf3fs::storage
