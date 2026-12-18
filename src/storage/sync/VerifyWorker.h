#pragma once

#include <atomic>
#include <condition_variable>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <mutex>

#include "client/storage/UpdateChannelAllocator.h"
#include "common/serde/Serde.h"
#include "common/utils/Address.h"
#include "common/utils/ConcurrencyLimiter.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/RobinHood.h"
#include "common/utils/Shards.h"
#include "fbs/storage/Common.h"
#include "storage/service/TargetMap.h"

namespace hf3fs::test {
struct StorageShutdownTestHelper;
}

namespace hf3fs::storage {

struct Components;

class VerifyWorker {
  friend struct hf3fs::test::StorageShutdownTestHelper;

 public:
  enum class JobType {
    Verify,
    Resync,
  };
  struct Job {
    JobType type{};
    VersionedChainId vChainId;

    TargetId targetId{};
    net::AddressList successorAddr{};
    monitor::TagSet tag{};
    // one AddressList per replica: all equivalent addresses of the replica's node.
    std::vector<net::AddressList> addresses{};
    std::vector<std::pair<ChunkId, size_t>> checksumMismatched{};
    std::vector<ChunkId> etagMismatched{};
    // for verify.
    std::vector<ChunkId> metaMismatchd{};
    // for resync.
    std::vector<ChunkId> legalDataLag{};
    std::vector<ChunkId> illegalDataLag{};
    std::vector<ChunkId> remoteExcess{};

    bool scanCompleted{};

    inline bool isVerify() const { return type == JobType::Verify; }
    inline bool isResync() const { return type == JobType::Resync; }
  };
  struct Meta {
    SERDE_STRUCT_FIELD(hasChunk, false);
    SERDE_STRUCT_FIELD(checksumMismatched, false);
    SERDE_STRUCT_FIELD(chunkLen, 0u);
    SERDE_STRUCT_FIELD(updateVer, ChunkVer{});
    SERDE_STRUCT_FIELD(commitVer, ChunkVer{});
    SERDE_STRUCT_FIELD(chainVer, ChainVer{});
    SERDE_STRUCT_FIELD(checksum, ChecksumInfo{});
    SERDE_STRUCT_FIELD(etag, ETag{});

   public:
    bool operator==(const Meta &other) const = default;
  };

  struct Config : ConfigBase<Config> {
    // Whether to enable resync tasks in the VerifyWorker.
    // ​​Only one Worker​​ will handle resync tasks across both ResyncWorker and VerifyWorker.
    CONFIG_ITEM(enable_resync, false);
    // Whether to enable verify tasks in the VerifyWorker.
    CONFIG_HOT_UPDATED_ITEM(enable_verify, false);
    CONFIG_HOT_UPDATED_ITEM(verify_task_interval, 1_d);
    // The batch size when performing the verify task. All chunks within the batch will be locked, and read operations
    // will be performed after locking. As a result, using smaller batch sizes is recommended.
    CONFIG_HOT_UPDATED_ITEM(verify_batch_size, 8u);
    // Whether to verify a chain in syncing state.
    CONFIG_HOT_UPDATED_ITEM(verify_syncing_chain, false);
    // The batch size when performing the resync task. All chunks within the batch will be locked, but there is no need
    // to read the chunk contents. Therefore, using larger batch sizes is recommended to minimize RPC calls.
    CONFIG_HOT_UPDATED_ITEM(resync_batch_size, 64u);
    // The batch size for forward operations triggered during resync task execution.
    CONFIG_HOT_UPDATED_ITEM(forward_batch_size, 16u);
    // Whether to perform offline target operations when encountering checksum mismatches.
    CONFIG_HOT_UPDATED_ITEM(offline_corrupted_target, false);
    // Whether to enable fatal log for checksum mismatched.
    CONFIG_HOT_UPDATED_ITEM(enable_fatal_log, true);
    // Timeout for obtaining the list of all chunk ids of the target. A duration of 30s is expected when the number of
    // chunks is extremely large.​​
    CONFIG_HOT_UPDATED_ITEM(get_chunk_ids_timeout, 30_s);
    // Whether to ignore etag mismatches. In earlier versions, etag mismatches would occur, which need to be located and
    // fixed manually.
    CONFIG_HOT_UPDATED_ITEM(ignore_etag_mismatches, false);

    CONFIG_HOT_UPDATED_ITEM(retry_first_wait, 100_ms);
    CONFIG_HOT_UPDATED_ITEM(retry_max_wait, 30_s);
    CONFIG_HOT_UPDATED_ITEM(retry_total_time, 1_min);

    CONFIG_ITEM(num_channels, 1024u);
    CONFIG_OBJ(verify_pool, DynamicCoroutinesPool::Config);
    CONFIG_OBJ(resync_pool, DynamicCoroutinesPool::Config);
    CONFIG_OBJ(verify_concurrency_limiter, ConcurrencyLimiterConfig, [](auto &c) { c.set_max_concurrency(8); });
    CONFIG_OBJ(resync_concurrency_limiter, ConcurrencyLimiterConfig, [](auto &c) { c.set_max_concurrency(64); });
    CONFIG_OBJ(forward_concurrency_limiter, ConcurrencyLimiterConfig, [](auto &c) { c.set_max_concurrency(64); });
  };
  VerifyWorker(const Config &config, Components &components);

  // start verify worker.
  Result<Void> start();

  // stop verify worker. End all tasks immediately.
  Result<Void> stopAndJoin();

 protected:
  void loop();

  // start handle job.
  static CoTask<void> startHandle(VerifyWorker *self, Job job);

  // handle verify/resync job.
  CoTryTask<Void> handleJob(Job &job);

  // handle a batch of chunks.
  CoTryTask<Void> handleBatch(Job &job, const std::set<ChunkId> &chunkIds);

  // handle forward task for resync job.
  CoTryTask<Void> handleForward(Job &job);

  // get address list for all replica.
  Result<Void> getAllAddresses(Job &job);

  // check the validity of the address.
  Result<Void> checkAddress(Job &job, TargetId targetId, const net::AddressList &addresses);

  // get all the chunk ids that have appeared.
  CoTryTask<robin_hood::unordered_set<ChunkId>> getAllChunkIds(const Job &job);

  // get chunk metas of all replicas for the batch of chunks.
  CoTryTask<std::vector<std::vector<Meta>>> getAllChunkMetas(const Job &job,
                                                             TargetPtr &target,
                                                             const std::set<ChunkId> &chunkIds);

  // get chunk metas for the batch of chunks.
  CoTryTask<std::vector<Meta>> getChunkMetas(const Job &job,
                                             const std::set<ChunkId> &chunkIds,
                                             net::AddressList address);

  // forward update io for resync.
  CoTryTask<Void> forward(const TargetPtr &target, const ClientId &clientId, ChunkId chunkId, UpdateType updateType);

  // notify successor that sync is done.
  CoTryTask<Void> sendSyncDone(const Job &job);

  // check chain version.
  Result<TargetPtr> checkChainVer(const Job &job);

  // wait batch forward.
  CoTryTask<Void> waitBatchForward(const Job &job, std::vector<CoTryTask<Void>> &batch);

 private:
  CoTryTask<void> forwardOnce(const TargetPtr &target,
                              const ClientId &clientId,
                              ChunkId chunkId,
                              UpdateType updateType);

  ConstructLog<"storage::VerifyWorker"> constructLog_;
  const Config &config_;
  Components &components_;
  folly::CPUThreadPoolExecutor executors_;
  DynamicCoroutinesPool verifyPool_;
  DynamicCoroutinesPool resyncPool_;
  client::UpdateChannelAllocator updateChannelAllocator_;
  ConcurrencyLimiter<uint32_t, 1> verifyConcurrencyLimiter_;
  ConcurrencyLimiter<uint32_t, 1> resyncConcurrencyLimiter_;
  ConcurrencyLimiter<uint32_t, 1> forwardConcurrencyLimiter_;

  std::mutex mutex_;
  std::condition_variable cond_;
  std::atomic<bool> stopping_ = false;
  std::atomic<bool> started_ = false;
  std::atomic<bool> stopped_ = false;

  struct TaskStatus {
    SERDE_STRUCT_FIELD(inResyncProgress, false);
    SERDE_STRUCT_FIELD(inVerifyProgress, false);
    SERDE_STRUCT_FIELD(lastResyncTime, RelativeTime{});
    SERDE_STRUCT_FIELD(lastVerifyTime, RelativeTime{});
    SERDE_STRUCT_FIELD(lastVerifySuccTime, RelativeTime{});
  };
  using TaskStatusMap = robin_hood::unordered_map<ChainId, TaskStatus>;
  Shards<TaskStatusMap, 32> shards_;
  std::atomic<uint64_t> requestId_{};
};

}  // namespace hf3fs::storage

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::storage::VerifyWorker::Job> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::VerifyWorker::Job &job, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(),
                          "{} {}@{}",
                          magic_enum::enum_name(job.type),
                          job.vChainId.chainId,
                          job.vChainId.chainVer);
  }
};

FMT_END_NAMESPACE
