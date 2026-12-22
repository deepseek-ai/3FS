#pragma once

#include <atomic>
#include <condition_variable>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <mutex>

#include "client/storage/UpdateChannelAllocator.h"
#include "common/monitor/Sample.h"
#include "common/serde/Serde.h"
#include "common/utils/ConcurrencyLimiter.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/Shards.h"
#include "fbs/storage/Common.h"
#include "storage/service/TargetMap.h"

namespace hf3fs::storage {

struct Components;

class ResyncWorker {
 public:
  enum FullSyncLevel {
    NONE,
    HEAVY,  // sync all.
  };
  struct Config : ConfigBase<Config> {
    CONFIG_ITEM(num_channels, 1024u);
    CONFIG_HOT_UPDATED_ITEM(batch_size, 16u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(enable_paged_sync, false);
    // Limits committed records per scan; retained writing records can exceed this limit.
    CONFIG_HOT_UPDATED_ITEM(metadata_page_size, 1u << 20, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(enable_rdma_pull, false);
    CONFIG_HOT_UPDATED_ITEM(sync_start_timeout, 10_s);
    CONFIG_HOT_UPDATED_ITEM(full_sync_chains, std::set<uint32_t>{});  // full sync all chains if it is empty.
    CONFIG_HOT_UPDATED_ITEM(full_sync_level, FullSyncLevel::NONE);
    CONFIG_OBJ(pool, DynamicCoroutinesPool::Config);
    // Bound concurrent retained metadata: a remote range and one local subpage, or legacy full snapshots.
    CONFIG_OBJ(metadata_concurrency_limiter, ConcurrencyLimiterConfig, [](auto &c) { c.set_max_concurrency(16); });
    // Historical name: the limit is charged per forwarded chunk, not per batch.
    CONFIG_OBJ(batch_concurrency_limiter, ConcurrencyLimiterConfig, [](auto &c) { c.set_max_concurrency(64); });
  };
  ResyncWorker(const Config &config, Components &components);

  // start resync worker.
  Result<Void> start();

  // stop resync worker. End all sync tasks immediately.
  Result<Void> stopAndJoin();

  static monitor::OperationRecorder &getResyncRecorder();

  static void setSyncingRemainingTargetsCount(size_t count);

  static void setSyncingRemainingChunksCount(size_t count, const monitor::TagSet &tag);

 protected:
  void loop();

  static CoTask<void> startHandle(ResyncWorker *self, VersionedChainId vChainId);

  // handle sync job.
  CoTryTask<void> handleSync(VersionedChainId vChainId);

  CoTryTask<void> handlePagedSync(VersionedChainId vChainId, bool &retryWithoutDelay);
  CoTryTask<void> handleLegacySync(VersionedChainId vChainId, bool &retryWithoutDelay);

  // forward sync request.
  CoTryTask<void> forward(const TargetPtr &target,
                          const monitor::TagSet &tag,
                          const ClientId &clientId,
                          ChunkId chunkId,
                          UpdateType updateType);

 private:
  enum class RecheckMethod { SyncScan, ProbeSyncScan, QueryChunk };
  CoTryTask<void> recheckChunk(TargetPtr &target, const ChunkId &chunkId, RecheckMethod &method);
  CoTryTask<std::optional<SyncChunkMeta>> fetchRecheckMetadata(const Target &target,
                                                               const ChunkId &chunkId,
                                                               RecheckMethod &method);
  CoTryTask<void> forwardOnce(const TargetPtr &target,
                              const ClientId &clientId,
                              ChunkId chunkId,
                              UpdateType updateType);

  ConstructLog<"storage::ResyncWorker"> constructLog_;
  const Config &config_;
  Components &components_;
  folly::CPUThreadPoolExecutor executors_;
  DynamicCoroutinesPool pool_;
  client::UpdateChannelAllocator updateChannelAllocator_;
  ConcurrencyLimiter<uint32_t> metadataConcurrencyLimiter_;
  ConcurrencyLimiter<uint32_t> forwardConcurrencyLimiter_;

  std::mutex mutex_;
  std::condition_variable cond_;
  std::atomic<bool> stopping_ = false;
  std::atomic<bool> started_ = false;
  std::atomic<bool> stopped_ = false;

  struct TaskStatus {
    SERDE_STRUCT_FIELD(isSyncing, false);
    SERDE_STRUCT_FIELD(lastSyncingTime, RelativeTime{});
  };
  using TaskStatusMap = robin_hood::unordered_map<ChainId, TaskStatus>;
  Shards<TaskStatusMap, 32> shards_;
  std::atomic_uint64_t requestId_;
};

}  // namespace hf3fs::storage
