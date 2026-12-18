#include "EcExecutor.h"

#include "erasure_coding/IErasureCode.h"

namespace hf3fs::ec_worker::server {

EcExecutor::EcExecutor(const EcConvertConfig &config, const flat::UserInfo &userInfo)
    : cfg_(config),
      userInfo_(userInfo),
      cpuExecutor_(config.num_exec_threads()),
      rdmabufPool_(net::RDMABufPool::create(config.convert_buffer_size(), config.convert_buffer_num())) {}

CoTryTask<Void> EcExecutor::submit(EcWorkerOperatorImpl *impl, std::shared_ptr<JobInfo> jobInfo) {
  auto jobId = jobInfo->getId();
  EcTask *taskRef = nullptr;
  {
    auto lockedSet = working_.wlock();
    if (stopSource_.isCancellationRequested()) {
      co_return makeError(StatusCode::kInterrupted, "ec executor is stopped");
    }
    if (lockedSet->size() >= cfg_.convert_buffer_num() * 32) {
      co_return makeError(StatusCode::kQueueFull);
    } else if (lockedSet->find(jobId) != lockedSet->end()) {
      co_return makeError(StatusCode::kQueueConflict);
    }
    auto args = jobInfo->encodingArgs;
    auto task = std::make_unique<EcTask>(impl, rdmabufPool_.get(), userInfo_, *jobInfo, args);
    taskRef = task.get();
    // the callback shares ownership of the job info, so a task that outlives the scan
    // round which submitted it (e.g. the scan coroutine is cancelled during shutdown)
    // never writes to freed memory.
    task->setCompletionCallback([jobInfo](bool success) { jobInfo->success = success; });
    (*lockedSet)[jobId] = std::move(task);
  }
  if (taskRef) {
    auto res = taskRef->start(cpuExecutor_, stopSource_.getToken());
    CO_RETURN_ON_ERROR(res);
  }
  co_return Void{};
}

Result<Void> EcExecutor::join() {
  // move tasks out and wait without holding the lock, so a concurrent requestStop()
  // is not blocked behind the (potentially long) waits here.
  robin_hood::unordered_map<JobInfo::JobId, std::unique_ptr<EcTask>> tasks;
  working_.wlock()->swap(tasks);
  for (auto &[id, task] : tasks) {
    auto waitRes = task->join();
    RETURN_AND_LOG_ON_ERROR(waitRes);
  }
  return Void{};
}

void EcExecutor::requestStop() { stopSource_.requestCancellation(); }

Result<Void> EcExecutor::terminate() {
  XLOGF(WARN, "Terminating ec executor");
  requestStop();
  return join();
}

}  // namespace hf3fs::ec_worker::server