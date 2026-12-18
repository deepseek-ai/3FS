#pragma once

#include <folly/io/async/EventBase.h>

#include "client/meta/MetaClient.h"
#include "client/mgmtd/IMgmtdClientForAdmin.h"
#include "client/storage/StorageClient.h"
#include "fbs/migration/SerdeService.h"
#include "migration/store/FileStore.h"
#include "migration/store/JobStore.h"
#include "migration/worker/CleanupTask.h"
#include "migration/worker/CopyTask.h"

namespace hf3fs::migration {

class JobExecutor : public folly::MoveOnly {
 public:
  class Config : public hf3fs::ConfigBase<Config> {
   public:
    CONFIG_OBJ(database, sql::DatabaseConfig);
    CONFIG_OBJ(job_store, TypedStoreConfig);
    CONFIG_OBJ(file_store, TypedStoreConfig);
    CONFIG_ITEM(num_exec_threads, uint32_t{32});
    CONFIG_ITEM(max_running_jobs, uint32_t{64});
    CONFIG_ITEM(check_new_reqs_interval, 10_s);
  };

 public:
  JobExecutor(client::IMgmtdClientForAdmin &mgmtdClient,
              meta::client::MetaClient &metaClient,
              storage::client::StorageClient &storageClient,
              const flat::UserInfo &userInfo,
              const Config &config);

  Result<Void> initialize();

  Result<Void> join();

  Result<Void> terminate();

  Result<JobRsp> submit(const JobInfo &job);

  Result<Void> run(bool loopForever = false);

 private:
  Result<JobRsp> startJob(JobInfo job);

  Result<JobRsp> stopJob(const JobInfo &job);

  template <typename T>
    requires std::is_base_of_v<Task, T>
  Result<Void> startTask(JobInfo &job, std::map<JobId, T> &taskMap);

  template <typename T>
    requires std::is_base_of_v<Task, T>
  Result<Void> stopTask(const JobInfo &job, std::map<JobId, T> &taskMap);

  template <typename T>
    requires std::is_base_of_v<Task, T>
  Result<Void> removeReadyTasks(std::map<JobId, T> &taskMap);

  Result<Void> execLoop();

 private:
  friend class SignalHandler;

  client::IMgmtdClientForAdmin &mgmtdClient_;
  meta::client::MetaClient &metaClient_;
  storage::client::StorageClient &storageClient_;
  std::shared_ptr<sql::Database> db_;
  std::unique_ptr<JobStore> jobStore_;
  std::unique_ptr<FileStore> fileStore_;
  const flat::UserInfo userInfo_;
  const Config &config_;
  folly::EventBase eventBase_;
  folly::CPUThreadPoolExecutor cpuExecutor_;
  std::map<JobId, JobInfo> runningJobs_;
  std::map<JobId, CopyTask> copyTasks_;
  std::map<JobId, CleanupTask> cleanupTasks_;
};

}  // namespace hf3fs::migration
