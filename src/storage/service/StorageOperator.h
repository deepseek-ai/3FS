#pragma once

#include <algorithm>
#include <atomic>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/container/EvictingCacheMap.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <vector>

#include "analytics/StructuredTraceLog.h"
#include "client/mgmtd/IMgmtdClientForServer.h"
#include "client/mgmtd/RoutingInfo.h"
#include "client/storage/StorageMessenger.h"
#include "client/storage/UpdateChannelAllocator.h"
#include "common/net/Server.h"
#include "common/net/Transport.h"
#include "common/net/ib/IBSocket.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Address.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/LockManager.h"
#include "common/utils/NicBandwidthLimiter.h"
#include "common/utils/Semaphore.h"
#include "common/utils/Shards.h"
#include "fbs/storage/Common.h"
#include "storage/aio/AioReadWorker.h"
#include "storage/service/BufferPool.h"
#include "storage/service/ReliableForwarding.h"
#include "storage/service/ReliableUpdate.h"
#include "storage/service/StorageAdminAuthConfig.h"
#include "storage/service/UserQosFairQueue.h"
#include "storage/service/UserQosLimiter.h"
#include "storage/store/StorageTargets.h"
#include "storage/update/UpdateWorker.h"

namespace hf3fs::storage {

struct Components;
struct QosDiskCharge;
struct PendingFairDispatch;

class StorageOperator {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_OBJ(admin_auth, StorageAdminAuthConfig);
    CONFIG_OBJ(write_worker, UpdateWorker::Config);
    CONFIG_OBJ(event_trace_log, analytics::StructuredTraceLog<StorageEventTrace>::Config);
    CONFIG_HOT_UPDATED_ITEM(max_num_results_per_query, uint32_t{100});
    CONFIG_HOT_UPDATED_ITEM(batch_read_job_split_size, uint32_t{1024});
    CONFIG_HOT_UPDATED_ITEM(batch_read_prepare_batch_size, uint32_t{4096});
    CONFIG_HOT_UPDATED_ITEM(post_buffer_per_bytes, 64_KB);
    CONFIG_HOT_UPDATED_ITEM(batch_read_ignore_chain_version, false);
    // Install the chain routing a storage peer sends with a forwarded update or its rejection,
    // ahead of the next routing snapshot. When disabled, the node only schedules a refresh.
    CONFIG_HOT_UPDATED_ITEM(follow_peer_chain_routing, true);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_rdma_writes, 256U);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_rdma_reads, 256U);
    CONFIG_HOT_UPDATED_ITEM(read_only, false);
    CONFIG_HOT_UPDATED_ITEM(rdma_transmission_req_timeout, 0_ms);
    // Timeout for the RDMA transmissions posted by batchRead (RDMA write) and batchWrite
    // (RDMA read). Passed to IBSocket::RDMAReqBatch::post: if the post does not complete
    // within this duration, IBSocketManager's periodic sweep (~200ms resolution) calls
    // forceQpError() on the IBSocket to flush a stuck hardware operation. Submitted WRs
    // are still awaited until terminal completions are consumed, so permanent device/CQ
    // failures can prevent completion even after this timeout.
    CONFIG_HOT_UPDATED_ITEM(rdma_write_post_timeout, 0_s);
    CONFIG_HOT_UPDATED_ITEM(reject_non_blob_client, false);
    CONFIG_HOT_UPDATED_ITEM(wait_for_public_state_in_enable_target, false);
    CONFIG_HOT_UPDATED_ITEM(verify_all_fragments, false);
    CONFIG_HOT_UPDATED_ITEM(check_fragment_checksums, true);
    CONFIG_HOT_UPDATED_ITEM(skip_deduplication, false);
    CONFIG_HOT_UPDATED_ITEM(sync_start_max_concurrency, 16u);
    CONFIG_HOT_UPDATED_ITEM(sync_start_compression_level, 1);
    CONFIG_HOT_UPDATED_ITEM(write_max_concurrency, 4096u);
    // Forwarding budget for completing one pending update, left by an earlier failure, before a new client update
    // of the same chunks is prepared.
    CONFIG_HOT_UPDATED_ITEM(resolve_pending_update_timeout, 10_s);
    CONFIG_DEPRECATED(apply_transmission_before_getting_semaphore,
                      resync_bandwidth_per_disk,
                      resync_bandwidth_burst_seconds,
                      resync_bandwidth_unlimited_disks);
    // Maximum outbound RDMA-write bandwidth per NIC for batchRead responses, expressed as
    // a fraction (0..1) of the NIC's physical line rate. When a read response's RDMA-write
    // would push the NIC over (line_rate x ratio), batchRead is refused (kRequestRefused)
    // and the client retries. Reads that do not transmit over RDMA (BYPASS_RDMAXMIT) are
    // never limited. A value of 0 disables the limit; for example, 0.8 caps each NIC
    // at 80% of its line rate.
    CONFIG_HOT_UPDATED_ITEM(max_rdma_read_bandwidth_ratio, 0.0);
    // Burst tolerance (seconds) for the NIC read bandwidth limiter: bucket capacity =
    // (line_rate x ratio) x burst_seconds. Smaller values smooth the traffic.
    CONFIG_HOT_UPDATED_ITEM(max_rdma_read_bandwidth_burst_seconds, 0.1);
    // Per-disk QoS for IOPS/bandwidth-bound disks (HDD) uses cascaded token buckets.
    // High uids bypass rate throttling but charge the shared per-disk budgets.
    // Medium uids queue for capacity left over by high and charge the low-class buckets.
    // All other uids queue for capacity left over by high and medium. Queueing is bounded per class
    // (medium/low_max_wait_time), beyond which the request is refused with
    // kBandwidthThrottled. Disk budgets come from disk_rules.
    CONFIG_OBJ(user_qos, UserQosLimiter::Config);
  };

  StorageOperator(const Config &config, Components &components)
      : config_(config),
        components_(components),
        updateWorker_(config_.write_worker()),
        storageEventTrace_(config.event_trace_log()),
        writeSemaphore_(config_.write_max_concurrency()),
        syncStartSemaphore_(config_.sync_start_max_concurrency()),
        adminAuthSemaphore_(config_.admin_auth().max_concurrency()) {
    std::vector<NicBandwidthLimiter::DeviceRate> nicRates;
    for (const auto &ibdev : net::IBDevice::all()) {
      concurrentRdmaWriteSemaphore_.try_emplace(ibdev->id(), config.max_concurrent_rdma_writes(), 10000);
      concurrentRdmaReadSemaphore_.try_emplace(ibdev->id(), config.max_concurrent_rdma_reads(), 10000);
      // linkSpeedGbps() may be 0 if it cannot be determined; the limiter treats such a NIC
      // as fail-open. Convert Gbit/sec to bytes/sec (1Gbps = 1e9 bits / 8).
      nicRates.push_back({ibdev->id(), ibdev->linkSpeedGbps() * 1'000'000'000ull / 8});
    }
    nicReadBandwidthLimiter_.init(nicRates);

    onConfigUpdated_ = config_.addCallbackGuard([this]() {
      for (auto &[_, semaphore] : concurrentRdmaWriteSemaphore_) {
        semaphore.changeUsableTokens(config_.max_concurrent_rdma_writes());
      }
      for (auto &[_, semaphore] : concurrentRdmaReadSemaphore_) {
        semaphore.changeUsableTokens(config_.max_concurrent_rdma_reads());
      }
      writeSemaphore_.changeUsableTokens(config_.write_max_concurrency());
      syncStartSemaphore_.changeUsableTokens(config_.sync_start_max_concurrency());
      adminAuthSemaphore_.changeUsableTokens(config_.admin_auth().max_concurrency());
    });
  }

  Result<Void> init(uint32_t numberOfDisks);

  Result<Void> stopAndJoin();

  struct AdminIdentity {
    flat::Uid uid{};
    std::optional<flat::NodeId> storageNode;

    std::string describe() const {
      return storageNode ? fmt::format("storage_node={}", *storageNode) : fmt::format("uid={}", uid);
    }
  };

  CoTryTask<AdminIdentity> validateAdmin(const flat::UserInfo &user, serde::CallContext &ctx);

  CoTryTask<BatchReadRsp> batchRead(const BatchReadReq &req, serde::CallContext &ctx);

  CoTryTask<WriteRsp> write(ServiceRequestContext &requestCtx, const WriteReq &req, const net::TransportPtr &tr);

  CoTryTask<UpdateRsp> update(ServiceRequestContext &requestCtx, const UpdateReq &req, const net::TransportPtr &tr);

  CoTryTask<QueryLastChunkRsp> queryLastChunk(ServiceRequestContext &requestCtx, const QueryLastChunkReq &req);

  CoTryTask<TruncateChunksRsp> truncateChunks(ServiceRequestContext &requestCtx, const TruncateChunksReq &req);

  CoTryTask<RemoveChunksRsp> removeChunks(ServiceRequestContext &requestCtx, const RemoveChunksReq &req);

  CoTryTask<TargetSyncInfo> syncStart(serde::CallContext &ctx, const SyncStartReq &req);

  CoTryTask<SyncChunkPage> syncScan(serde::CallContext &ctx, const SyncScanReq &req);

  CoTryTask<SyncDoneRsp> syncDone(const SyncDoneReq &req, const serde::CallContext *ctx = nullptr);

  CoTryTask<SpaceInfoRsp> spaceInfo(const SpaceInfoReq &req);

  CoTryTask<CreateTargetRsp> createTarget(const CreateTargetReq &req);

  CoTryTask<OfflineTargetRsp> offlineTarget(const OfflineTargetReq &req, const serde::CallContext *ctx = nullptr);

  CoTryTask<RemoveTargetRsp> removeTarget(const RemoveTargetReq &req);

  CoTryTask<QueryTargetsRsp> queryTargets(const QueryTargetsReq &req);

  CoTryTask<EnableTargetRsp> enableTarget(const EnableTargetReq &req);

  CoTryTask<ChunkEngineUsageRsp> chunkEngineUsage(const ChunkEngineUsageReq &req);

  CoTryTask<QueryChunkRsp> queryChunk(const QueryChunkReq &req);

  CoTryTask<GetAllChunkMetadataRsp> getAllChunkMetadata(const GetAllChunkMetadataReq &req,
                                                        const serde::CallContext *ctx = nullptr);

  CoTryTask<ListChunksRsp> listChunks(ServiceRequestContext &requestCtx, const ListChunksReq &req);

  CoTryTask<MergeQueryChunksRsp> mergeQueryChunks(ServiceRequestContext &requestCtx, const MergeQueryChunksReq &req);

  CoTryTask<BatchCopyRsp> batchCopy(ServiceRequestContext &requestCtx,
                                    const BatchCopyReq &req,
                                    const net::TransportPtr &tr);

  // Used by StorageService to decide whether to break down read metrics by priority.
  bool readUserQosEnabled() const {
    return UserQosLimiter::rateEnabled(UserQosLimiter::Op::kRead, userQosLimiter_.diskRatesSnapshot());
  }

  // Priority class of the uid under the current (hot-updatable) user QoS config.
  UserQosLimiter::Priority classifyUserQosPriority(uint32_t uid) const {
    return UserQosLimiter::classify(config_.user_qos(), uid);
  }

 protected:
  Result<TargetPtr> getHeadForWrite(VersionedChainId requested, const Target *admitted = nullptr);

  // Strict lookup for a forwarded update. It never waits: the update carries the predecessor's
  // chain routing, which this node follows when it is behind. Otherwise the predecessor retries.
  Result<TargetPtr> getTargetForUpdate(const ServiceRequestContext &requestCtx, const UpdateReq &req);

  using ChunkMetadataProcessor = std::function<CoTryTask<void>(const ChunkId &, const ChunkMetadata &)>;

  // Prepare read segments and charge rate limits. Client requests can defer fair
  // dispatch until their buffers are ready. Internal sync-forward reads use rate limits only.
  CoTryTask<void> admitReadBatch(BatchReadJob &batch,
                                 const flat::UserInfo &userInfo,
                                 PendingFairDispatch *pending,
                                 UserQosLimiter::DiskRatesSnapshot diskRates,
                                 const serde::CallContext *callContext = nullptr);

  // Charge only disks participating in QoS under the request's snapshot.
  CoTryTask<void> userQosAdmission(UserQosLimiter::Op op,
                                   const flat::UserInfo &userInfo,
                                   std::span<const QosDiskCharge> charges,
                                   PendingFairDispatch *pending,
                                   UserQosLimiter::DiskRatesSnapshot diskRates,
                                   const serde::CallContext *callContext);

  CoTryTask<UserQosFairQueue::Permit> dispatchUserQos(UserQosLimiter::Op op,
                                                      const flat::UserInfo &userInfo,
                                                      PendingFairDispatch &pending,
                                                      const serde::CallContext *callContext);

  // Returns a chained batch response with same length if the chained batch request succeeds;
  // otherwise returns an error result with length 1.
  CoTask<IOResult> handleUpdate(ServiceRequestContext &requestCtx,
                                UpdateReq &req,
                                const net::TransportPtr &tr,
                                TargetPtr &target,
                                std::span<const SourceChunk> sourceChunks = {},
                                WriteAdmissionContext *writeAdmission = nullptr);

  // Complete the update that left a pending version of this chunk, together with the rest of its batch. The
  // versions are sent down the chain again and committed once the successor confirms the same content. On an
  // error they stay pending. The caller must not hold any chunk lock.
  CoTryTask<void> resolvePendingUpdate(ServiceRequestContext &requestCtx, TargetPtr target, const ChunkId &chunkId);

  // The result of a client update that was completed by resolvePendingUpdate.
  std::optional<IOResult> findResolvedUpdate(const MessageTag &tag, const UpdateReq &req, const Target &target);

  CoTask<IOResult> doUpdate(ServiceRequestContext &requestCtx,
                            UpdateIO &updateIO,
                            CommitContext &commitCtx,
                            const UpdateOptions &updateOptions,
                            uint32_t featureFlags,
                            const std::shared_ptr<StorageTarget> &target,
                            const net::TransportPtr &tr,
                            net::RDMABuf rdmaBuf,
                            std::span<const SourceChunk> sourceChunks,
                            bool rdmaDataReady = false);

  CoTask<IOResult> doPersist(ServiceRequestContext &requestCtx,
                             CommitContext &commitCtx,
                             const UpdateOptions &updateOptions,
                             uint32_t featureFlags,
                             const std::shared_ptr<StorageTarget> &target);

  CoTask<IOResult> doCommit(ServiceRequestContext &requestCtx,
                            CommitContext &commitCtx,
                            const UpdateOptions &updateOptions,
                            uint32_t featureFlags,
                            const std::shared_ptr<StorageTarget> &target);

  Result<std::vector<std::pair<ChunkId, ChunkMetadata>>> doQuery(ServiceRequestContext &requestCtx,
                                                                 const VersionedChainId &vChainId,
                                                                 const ChunkIdRange &chunkIdRange);

  CoTryTask<uint32_t> processQueryResults(ServiceRequestContext &requestCtx,
                                          const VersionedChainId &vChainId,
                                          const ChunkIdRange &chunkIdRanges,
                                          ChunkMetadataProcessor processor,
                                          bool &moreChunksInRange);

  CoTask<IOResult> doTruncate(ServiceRequestContext &requestCtx,
                              const TruncateChunkOp &op,
                              flat::UserInfo userInfo,
                              uint32_t featureFlags);

  CoTask<IOResult> doRemove(ServiceRequestContext &requestCtx,
                            const RemoveChunksOp &op,
                            flat::UserInfo userInfo,
                            uint32_t featureFlags);

  CoTask<IOResult> doCopy(ServiceRequestContext &requestCtx,
                          const CopyIO &copyIO,
                          const net::TransportPtr &tr,
                          flat::UserInfo userInfo,
                          uint32_t featureFlags);

 private:
  friend class ReliableForwarding;
  friend class ReliableUpdate;

  void applyHeadDeduplicationPolicy(UpdateReq &req, const Target &target) const;
  std::optional<flat::NodeId> registeredStoragePeer(const serde::CallContext &ctx) const;

  void offlineDiskOnWriteError(const std::shared_ptr<StorageTarget> &target,
                               const Status &error,
                               std::string_view phase,
                               UpdateChecksumMismatchSource checksumMismatchSource);

  ConstructLog<"storage::StorageOperator"> constructLog_;
  const Config &config_;
  Components &components_;
  UpdateWorker updateWorker_;

  // Retries of a resolved update must not be applied again on top of newer versions.
  static constexpr size_t kMaxResolvedUpdates = 16384;
  static constexpr size_t kResolvedUpdateShards = 64;
  struct ResolvedUpdates : folly::EvictingCacheMap<std::string, std::map<ChunkId, IOResult>> {
    ResolvedUpdates()
        : EvictingCacheMap(kMaxResolvedUpdates / kResolvedUpdateShards) {}
  };
  Shards<ResolvedUpdates, kResolvedUpdateShards> resolvedUpdates_;
  std::atomic<bool> hasResolvedUpdates_{};
  const ClientId resolverClientId_ = ClientId::random();
  std::atomic<uint64_t> resolverRequestId_{};
  client::UpdateChannelAllocator resolverChannels_{client::UpdateChannelAllocator::kMaxNumChannels};

  analytics::StructuredTraceLog<StorageEventTrace> storageEventTrace_;
  std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
  std::map<uint8_t, hf3fs::Semaphore> concurrentRdmaWriteSemaphore_;
  std::map<uint8_t, hf3fs::Semaphore> concurrentRdmaReadSemaphore_;
  hf3fs::Semaphore writeSemaphore_;
  hf3fs::Semaphore syncStartSemaphore_;
  hf3fs::Semaphore adminAuthSemaphore_;
  NicBandwidthLimiter nicReadBandwidthLimiter_;
  UserQosLimiter userQosLimiter_;
  UserQosFairQueue userQosFairQueue_;
  std::atomic<uint64_t> totalReadBytes_{};
  std::atomic<uint64_t> totalReadIOs_{};
};

}  // namespace hf3fs::storage
