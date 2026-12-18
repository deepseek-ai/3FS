#include "JobExecutor.h"

#include <boost/core/ignore_unused.hpp>
#include <csignal>
#include <folly/io/async/AsyncSignalHandler.h>

namespace hf3fs::migration {

class SignalHandler : public folly::AsyncSignalHandler {
 public:
  SignalHandler(JobExecutor *exec)
      : AsyncSignalHandler(&exec->eventBase_),
        exec_(exec) {}

  // This method will be called when a signal is caught
  void signalReceived(int signum) noexcept override {
    fprintf(stderr, "Received signal: %s(%d)\n", strsignal(signum), signum);

    if (signum == SIGINT) {
      fprintf(stderr, "Handling SIGINT (Ctrl+C), stopping executor.\n");
      exec_->terminate();
    }
  }

 private:
  JobExecutor *exec_;
};

JobExecutor::JobExecutor(client::IMgmtdClientForAdmin &mgmtdClient,
                         meta::client::MetaClient &metaClient,
                         storage::client::StorageClient &storageClient,
                         const flat::UserInfo &userInfo,
                         const Config &config)
    : mgmtdClient_(mgmtdClient),
      metaClient_(metaClient),
      storageClient_(storageClient),
      userInfo_(userInfo),
      config_(config),
      eventBase_(),
      cpuExecutor_(config_.num_exec_threads()) {}

Result<Void> JobExecutor::initialize() {
  CHECK_RESULT(db, sql::Database::open(config_.database()));
  {
    auto openRes = JobStore::open(db, config_.job_store());
    RETURN_AND_LOG_ON_ERROR(openRes);
    jobStore_ = std::move(openRes.value());
  }
  {
    auto openRes = FileStore::open(db, config_.file_store());
    RETURN_AND_LOG_ON_ERROR(openRes);
    fileStore_ = std::move(openRes.value());
  }
  return Void{};
}

Result<Void> JobExecutor::join() {
  for (auto &[id, task] : copyTasks_) {
    auto waitRes = task.join();
    RETURN_AND_LOG_ON_ERROR(waitRes);
  }

  for (auto &[id, task] : cleanupTasks_) {
    auto waitRes = task.join();
    RETURN_AND_LOG_ON_ERROR(waitRes);
  }

  return Void{};
}

Result<Void> JobExecutor::terminate() {
  XLOGF(WARN, "Stopping event loop of job executor");
  eventBase_.terminateLoopSoon();

  for (auto &[id, task] : copyTasks_) {
    auto waitRes = task.terminate();
    RETURN_AND_LOG_ON_ERROR(waitRes);
  }

  for (auto &[id, task] : cleanupTasks_) {
    auto waitRes = task.terminate();
    RETURN_AND_LOG_ON_ERROR(waitRes);
  }

  return Void{};
}

Result<JobRsp> JobExecutor::submit(const JobInfo &job) {
  auto insertRes = jobStore_->insert(job);
  RETURN_AND_LOG_ON_ERROR(insertRes);
  XLOGF(INFO, "Inserted new job into database: {}", *insertRes);
  return JobRsp{.id = insertRes->id, .status = insertRes->state.status};
}

template <typename T>
  requires std::is_base_of_v<Task, T>
Result<Void> JobExecutor::startTask(JobInfo &job, std::map<JobId, T> &taskMap) {
  auto routingInfo = mgmtdClient_.getRoutingInfo();

  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    XLOGF(CRITICAL, "Failed to get routing info");
    return makeError(StorageClientCode::kRoutingError);
  }

  XLOGF(INFO, "Latest routing info obtained: {}", routingInfo->raw()->routingInfoVersion);

  const auto chainTableInfo = routingInfo->raw()->getChainTable(job.req.dstTableId);
  if (chainTableInfo == nullptr) {
    XLOGF(CRITICAL, "Failed to get chain table with id: {}", job.req.dstTableId);
    return makeError(StorageClientCode::kRoutingError);
  }

  auto [taskIter, insertRes] = taskMap.try_emplace(job.id,
                                                   metaClient_,
                                                   storageClient_,
                                                   routingInfo->raw(),
                                                   userInfo_,
                                                   *jobStore_,
                                                   *fileStore_,
                                                   job);
  if (!insertRes) {
    XLOGF(ERR, "Failed to create and insert {} for job: {}", nameof::nameof_type<T>(), job);
    return makeError(StatusCode::kInvalidArg);
  }

  auto &[_, task] = *taskIter;
  auto startRes = task.start(cpuExecutor_);
  if (!startRes) {
    XLOGF(ERR, "Failed to start {} for job: {}", nameof::nameof_type<T>(), job);
    return makeError(StatusCode::kUnknown);
  }

  XLOGF(INFO, "Started {} for job: {}", nameof::nameof_type<T>(), job);
  return Void{};
}

Result<JobRsp> JobExecutor::startJob(JobInfo job) {
  if (job.req.chunkSize % 4_KB) {
    XLOGF(CRITICAL, "Chunk size is not a multiplier of 4KB: {}", job.req.chunkSize);
    job.state.status = JobStatus::Failed;
    auto updateRes = jobStore_->updateState(job);
    RETURN_AND_LOG_ON_ERROR(updateRes);
    return makeError(StatusCode::kInvalidArg);
  }

  if (job.req.cutoffTime >= UtcTime::now()) {
    XLOGF(CRITICAL, "Cutoff time is greater or equal to current time: {}", job.req.cutoffTime);
    job.state.status = JobStatus::Failed;
    auto updateRes = jobStore_->updateState(job);
    RETURN_AND_LOG_ON_ERROR(updateRes);
    return makeError(StatusCode::kInvalidArg);
  }

  if (copyTasks_.size() >= config_.max_running_jobs()) {
    job.state.status = JobStatus::Pending;
    auto updateRes = jobStore_->updateState(job);
    RETURN_AND_LOG_ON_ERROR(updateRes);
    return JobRsp{.id = job.id, .status = job.state.status};
  }

  if (job.state.startTime == UtcTime{}) job.state.startTime = UtcClock::now();
  job.state.status = JobStatus::Running;
  auto updateRes = jobStore_->updateState(job);
  RETURN_AND_LOG_ON_ERROR(updateRes);

  auto [jobIter, insertRes] = runningJobs_.try_emplace(job.id, job);
  if (!insertRes) {
    XLOGF(ERR, "Failed to create and insert running job: {}", job);
    return makeError(StatusCode::kInvalidArg);
  }

  {
    auto startRes = startTask(jobIter->second, copyTasks_);
    RETURN_AND_LOG_ON_ERROR(startRes);
  }

  {
    auto startRes = startTask(jobIter->second, cleanupTasks_);
    RETURN_AND_LOG_ON_ERROR(startRes);
  }

  return JobRsp{.id = job.id, .status = job.state.status};
}

template <typename T>
  requires std::is_base_of_v<Task, T>
Result<Void> JobExecutor::stopTask(const JobInfo &job, std::map<JobId, T> &taskMap) {
  auto taskIter = taskMap.find(job.id);
  if (taskIter == taskMap.end()) {
    XLOGF(WARN, "Cannot find {} of {}", nameof::nameof_type<T>(), job);
    return Void{};
  }

  auto &[_, task] = *taskIter;
  auto stopRes = task.terminate();
  if (!stopRes) {
    XLOGF(ERR, "Failed to stop {} of {}", nameof::nameof_type<T>(), job);
    return makeError(stopRes.error());
  }

  XLOGF(INFO, "Stopped {} of {}", nameof::nameof_type<T>(), job);
  taskMap.erase(taskIter);
  return Void{};
}

Result<JobRsp> JobExecutor::stopJob(const JobInfo &job) {
  auto jobIter = runningJobs_.find(job.id);
  if (jobIter == runningJobs_.end()) {
    XLOGF(ERR, "Cannot find running job: {}", job);
    return JobRsp{.id = job.id, .status = JobStatus::Stopped};
  }

  {
    auto stopRes = stopTask(job, copyTasks_);
    RETURN_AND_LOG_ON_ERROR(stopRes);
  }

  {
    auto stopRes = stopTask(job, cleanupTasks_);
    RETURN_AND_LOG_ON_ERROR(stopRes);
  }

  jobIter->second.state.status = JobStatus::Stopped;
  auto updateRes = jobStore_->updateState(job);
  RETURN_AND_LOG_ON_ERROR(updateRes);

  return JobRsp{.id = job.id, .status = job.state.status};
}

/**
  the migration jobs are stored in:
    job_info schema: flattened struct JobInfo
  the migration state of each file is stored in meta inode instead of the SQL database

  running_workers = []

  once the migration program started, it enters the following loop:

  first move previous running jobs to pending status:
    UPDATE job_info SET status = Pending where status = Running

  while true:
    stop workers if stop requests found the queue:
      stopped_jobs = SELECT * from job_info where cmd = Stop and status in (Pending, Running)
      UPDATE job_info SET status = Stopped where cmd = Stop and status in (Pending, Running)

    for job in stopped_jobs:
      stop workers of job

    create new jobs for start requests found the queue:
      UPDATE job_info SET status = Pending where cmd = Start and status = New

    pending_jobs = SELECT * from job_info where status = Pending order by priority desc

    for job in pending_jobs:
      if len(running_works) >= max_running_worker:
        UPDATE job_info SET status = Pending where id = job.id
      else:
        UPDATE job_info SET status = Running where id = job.id
        running_workers += [CopyWorker(job), CleanWorker(job)]

    remaining_workers = []
    for worker in running_workers:
      if worker failed:
        UPDATE job_info SET status = Failed where id = worker.job.id
      elif worker is running:
        UPDATE job_info SET state = worker.state where id = worker.job.id
        remaining_workers += worker
      elif worker is CopyWorker and worker succeeded:
        UPDATE job_info SET state = worker.state where id = worker.job.id
      elif worker is CleanWorker and worker succeeded:
        UPDATE job_info SET status = Succeeded where id = worker.job.id
    running_workers = remaining_workers

 */
Result<Void> JobExecutor::run(bool loopForever) {
  SignalHandler signalHandler(this);
  signalHandler.registerSignalHandler(SIGINT);

  eventBase_.scheduleAt([this]() { this->execLoop(); }, eventBase_.now());
  XLOGF(INFO, "Event loop started");
  if (loopForever)
    eventBase_.loopForever();
  else
    eventBase_.loopOnce();
  XLOGF(INFO, "Event loop stopped");

  return Void{};
}

template <typename T>
  requires std::is_base_of_v<Task, T>
Result<Void> JobExecutor::removeReadyTasks(std::map<JobId, T> &taskMap) {
  for (auto taskIter = taskMap.begin(); taskIter != taskMap.end();) {
    auto &[_, task] = *taskIter;
    if (task.isReady()) {
      XLOGF(INFO, "Removed stopped {} of {} from running task map", nameof::nameof_type<T>(), task.job());
      taskIter = taskMap.erase(taskIter);
    }
  }

  return Void{};
}

Result<Void> JobExecutor::execLoop() {
  removeReadyTasks(copyTasks_);
  removeReadyTasks(cleanupTasks_);

  XLOGF(INFO, "Checking for new requests");
  std::vector<JobInfo> jobs;

  {
    std::array cmd{Command::Stop};
    std::array status{JobStatus::Running, JobStatus::Pending};

    auto findRes = jobStore_->find(cmd, status);
    RETURN_AND_LOG_ON_ERROR(findRes);
    XLOGF(INFO, "Found {} stop requests", findRes->size());
    jobs.insert(jobs.end(), findRes->begin(), findRes->end());
  }

  {
    std::array cmd{Command::Start};
    std::array status{JobStatus::Stopped, JobStatus::Running, JobStatus::Pending, JobStatus::New};

    auto findRes = jobStore_->find(cmd, status);
    RETURN_AND_LOG_ON_ERROR(findRes);
    XLOGF(INFO, "Found {} start requests", findRes->size());
    jobs.insert(jobs.end(), findRes->begin(), findRes->end());
  }

  for (const auto &job : jobs) {
    switch (job.req.cmd) {
      case Command::Start:
        RETURN_AND_LOG_ON_ERROR(startJob(job));
        break;
      case Command::Stop:
        RETURN_AND_LOG_ON_ERROR(stopJob(job));
        break;
      case Command::Undefined:
        break;
    }
  }

  eventBase_.scheduleAt([this]() { this->execLoop(); }, eventBase_.now() + config_.check_new_reqs_interval());
  return Void{};
}

}  // namespace hf3fs::migration
