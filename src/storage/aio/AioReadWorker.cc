#include "storage/aio/AioReadWorker.h"

#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <folly/system/ThreadName.h>

#include "common/monitor/Recorder.h"
#include "storage/aio/AioStatus.h"
#include "storage/aio/BatchReadJob.h"

namespace hf3fs::storage {

monitor::LatencyRecorder batchReadInQueueRecorder{"storage.batch_read_in_queue.latency"};
monitor::CountRecorder aioRunningThreadsCount{"storage.aio_running_threads.count", std::nullopt, false};

AioReadWorker::~AioReadWorker() { stopAndJoin(); }

Result<Void> AioReadWorker::start() {
  uint32_t numThreads = config_.num_threads();
  for (auto i = 0u; i < numThreads; ++i) {
    executors_.add([&]() {
      IoUringStatus ioUringStatus;
      {
        SCOPE_EXIT { ++initialized_; };
        auto aioInitResult = ioUringStatus.init(config_.max_events());
        if (UNLIKELY(!aioInitResult)) {
          XLOGF(ERR, "aio status init failed: {}", aioInitResult.error());
          *initResult_.lock() = std::move(aioInitResult);
          return;
        }
      }
      run(ioUringStatus);
    });
  }
  for (int i = 0; initialized_ != numThreads; ++i) {
    XLOGF_IF(INFO, i % 5 == 0, "Waiting for AioReadWorker@{}::run start...", fmt::ptr(this));
    std::this_thread::sleep_for(100_ms);
  }
  RETURN_AND_LOG_ON_ERROR(*initResult_.lock());
  return Void{};
}

Result<Void> AioReadWorker::stopAndJoin() {
  for (auto i = 0u; i < config_.num_threads(); ++i) {
    queue_.enqueue(AioReadJobIterator{});
  }
  executors_.join();
  return Void{};
}

Result<Void> AioReadWorker::run(IoUringStatus &status) {
  aioRunningThreadsCount.addSample(1);
  auto guard = folly::makeGuard([] { aioRunningThreadsCount.addSample(-1); });

  while (true) {
    // 1. try to fetch a batch read job.
    aioRunningThreadsCount.addSample(-1);
    auto it = queue_.dequeue();  // waiting.
    aioRunningThreadsCount.addSample(1);
    if (it.isNull()) {
      XLOGF(DBG, "Stop AioReadWorker {}...", fmt::ptr(this));
      return Void{};
    }
    batchReadInQueueRecorder.addSample(RelativeTime::now() - it.startTime());
    it->batch().resetStartTime();

    status.setAioReadJobIterator(it);

    do {
      // 2. collect a batch of read jobs.
      status.collect();

      // 3. submit a batch of read jobs.
      status.submit();

      // 4. wait a batch of events.
      while (status.inflight()) {
        status.reap(config_.min_complete());
      };
    } while (status.hasUnfinishedBatchReadJob());
  }

  return Void{};
}

}  // namespace hf3fs::storage
