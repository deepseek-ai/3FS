#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <mutex>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/Duration.h"

namespace hf3fs::storage {

struct Components;

class SyncMetaKvWorker {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_DEPRECATED(sync_meta_kv_interval);
    CONFIG_HOT_UPDATED_ITEM(flush_chunk_engine_interval, 3_s);
  };

  SyncMetaKvWorker(const Config &config, Components &components);

  Result<Void> start();

  Result<Void> stopAndJoin();

 protected:
  void loop();

  void flushChunkEngines();

 private:
  ConstructLog<"storage::SyncMetaKvWorker"> constructLog_;
  const Config &config_;
  Components &components_;
  folly::CPUThreadPoolExecutor executors_;

  std::mutex mutex_;
  std::condition_variable cond_;
  std::atomic<bool> stopping_ = false;
  std::atomic<bool> started_ = false;
  std::atomic<bool> stopped_ = false;
  std::vector<uint8_t> chunkEngineFlushFailed_;
};

}  // namespace hf3fs::storage
