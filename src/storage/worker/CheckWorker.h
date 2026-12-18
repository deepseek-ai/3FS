#pragma once

#include <atomic>
#include <condition_variable>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <mutex>

#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/SysResource.h"
#include "storage/service/TargetMap.h"

namespace hf3fs::storage {

struct Components;

class CheckWorker {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(update_target_size_interval, 10_s);
    CONFIG_DEPRECATED(emergency_recycling_ratio);
    CONFIG_HOT_UPDATED_ITEM(disk_low_space_threshold, 0.96);
    CONFIG_HOT_UPDATED_ITEM(disk_reject_create_chunk_threshold, 0.98);
    CONFIG_HOT_UPDATED_ITEM(check_disk_writable_timeout, 60_s);
    CONFIG_HOT_UPDATED_ITEM(enable_fragment_checksums_backfill, false);
    CONFIG_HOT_UPDATED_ITEM(heartbeat_interval, 1_s);
    // Interval between expired-client cleanups.  Each round calls mgmtd
    // ListClientSessions (one RPC per storage node), so keep it long to avoid
    // piling load onto mgmtd in large clusters.  Test setups override this
    // with a short interval to exercise the cleanup.
    CONFIG_HOT_UPDATED_ITEM(clean_up_expired_clients_interval, 1_h);
  };

  CheckWorker(const Config &config, Components &components);

  // start check worker. `metaRocksdbPath` is the optional standalone root path of
  // chunk engine meta RocksDBs. if non-empty, its writability is checked as well and
  // all targets are offlined when it fails.
  Result<Void> start(const std::vector<Path> &targetPaths,
                     const std::vector<SysResource::DiskInfo> &diskInfos,
                     const Path &metaRocksdbPath = {});

  // stop check worker. End all tasks immediately.
  Result<Void> stopAndJoin();

  // check hf3fs path writable or not.
  static bool checkWritable(const Path &path);

 protected:
  void loop(const std::vector<Path> &targetPaths,
            const std::vector<SysResource::DiskInfo> &diskInfos,
            const Path &metaRocksdbPath);

  void checkWritableLoop(const Path &path,
                         std::atomic<bool> &writableFlag,
                         std::atomic<RelativeTime> &lastWritableTimestamp);

  void reloadOfflineTargets();

 private:
  ConstructLog<"storage::CheckWorker"> constructLog_;
  const Config &config_;
  Components &components_;
  folly::CPUThreadPoolExecutor executors_;

  std::vector<std::shared_ptr<std::atomic<bool>>> writableFlags_;
  std::vector<std::shared_ptr<std::atomic<RelativeTime>>> lastWritableTimestamps_;
  std::shared_ptr<std::atomic<bool>> metaPathWritableFlag_;
  std::shared_ptr<std::atomic<RelativeTime>> metaPathLastWritableTimestamp_;

  std::mutex mutex_;
  std::condition_variable cond_;
  std::atomic<bool> stopping_ = false;
  std::atomic<bool> started_ = false;
  std::atomic<bool> stopped_ = false;
  std::atomic<bool> enable_fragment_checksums_backfill_ = false;
};

}  // namespace hf3fs::storage
