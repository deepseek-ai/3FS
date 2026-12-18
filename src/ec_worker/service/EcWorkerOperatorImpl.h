#pragma once

#include "EcWorkerData.h"
#include "EcWorkerOperation.h"
#include "EcWorkerOperator.h"
#include "analytics/StructuredTraceLog.h"
#include "client/storage/blob/Blob.h"
#include "common/kv/IKVEngine.h"
#include "common/kv/WithTransaction.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/TokenBucketRateLimiter.h"
#include "ec_worker/background/EcExecutor.h"
#include "ec_worker/background/ResyncCoordinator.h"
#include "ec_worker/protocol/EventLog.h"
#include "ec_worker/utils/EcScanTracker.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fdb/FDBRetryStrategy.h"
#include "fdb/HybridKvEngine.h"

namespace hf3fs::ec_worker::server {

// Returns true if every mapped EC chain has at least one SERVING target according to
// admin_cli's TargetInfo publicState rule. Missing chain/target metadata is unavailable.
bool ecEncodeTargetChainsAvailable(const flat::RoutingInfo &routingInfo,
                                   const flat::CrEcMappingInfo &crEcMapping,
                                   uint32_t groupIdx);

// Returns true if at least one target in the source CR chain is currently serving on a
// heartbeat-connected storage node, i.e. the chain still has a usable replica to read the
// chunk from and to commit the CR->EC conversion to. Only chains without any usable target
// are skipped, so a background conversion never waits through client retry budgets for an
// already-known-unavailable target while a healthy spare replica exists.
bool ecEncodeSourceChainAvailable(const flat::RoutingInfo &routingInfo, flat::ChainId chainId);

// Returns the first chain that GC of `gcInfo` on CR chain `crChainId` would update but that has
// no SERVING target: the CR chain itself or one of the blob's EC fragment chains (ChainId(0) if
// the EC chains cannot be resolved). Such a GC can only fail, and each retry re-sends ETag
// conditional removes to the fragments already deleted on the other EC chains, so scanGc skips
// the blob until the chain serves again.
std::optional<flat::ChainId> getUnservingGcChain(const flat::RoutingInfo &routingInfo,
                                                 flat::ChainId crChainId,
                                                 const storage::client::blob::GcInfo &gcInfo);

// Returns true if the CR-EC mapping is in the `convertMappingIds` whitelist.
// An empty `convertMappingIds` list means no mapping is converted.
bool ecConvertMappingEnabled(const std::vector<uint32_t> &convertMappingIds, flat::CrEcMappingId mappingId);

struct EcWorkerOperatorImpl {
  /**
   * @brief Constructs an EC worker operator implementation
   * @param server Reference to the EC worker server
   * @param config EC worker configuration
   */
  EcWorkerOperatorImpl(EcWorkerServer &server, const EcWorkerConfig &config);

  /**
   * @brief Destructor for EC worker operator implementation
   */
  ~EcWorkerOperatorImpl();

  /**
   * @brief Stops the EC worker operator and cleans up resources
   * @return CoTask that completes when stop operation is finished
   */
  CoTask<void> stop();

  /**
   * @brief Persists target data for resync chain status
   * @param chainId The chain ID to persist data for
   * @param txn Read-write transaction for database operations
   * @param data Resync chain status data to persist
   * @return CoTryTask that completes when persistence is done
   */
  static CoTryTask<Void> persistTargetData(flat::ChainId chainId,
                                           kv::IReadWriteTransaction &txn,
                                           const ResyncChainStatus &data);

  /**
   * @brief Executes a handler within a read-write transaction with retry logic
   * @tparam Handler Handler type that operates on a transaction
   * @tparam Result Result type of the handler
   * @param desc Description for logging purposes
   * @param chainId Chain ID for transaction context
   * @param handler Handler function to execute within transaction
   * @return Result of the handler execution
   */
  template <typename Handler, typename Result = std::invoke_result_t<Handler, kv::IReadWriteTransaction &>>
  Result withReadWriteTxn(std::string_view desc, flat::ChainId chainId, Handler &&handler) {
    auto strategy = createRetryStrategy();
    auto res = co_await kv::WithTransaction(strategy).run(
        kvEngine_->createReadWriteTransaction(),
        [&](kv::IReadWriteTransaction &txn) -> Result { co_return co_await handler(txn); });
    if (!res) {
      XLOGF(FATAL, "Fail to run read write txn: {}. desc={}, chainId={}", res.error(), desc, chainId);
    }
    co_return res;
  }

  /**
   * @brief Executes a function with read-only access to chain data
   * @tparam F Function type that operates on const chain data
   * @param cid Chain ID to access data for
   * @param f Function to execute with const chain data
   * @return Result of the function execution
   */
  template <typename F>
  auto withConstData(flat::ChainId cid, F &&f) {
    auto dataPtr = state_.getChain(cid)->sharedData.load(std::memory_order_acquire);
    return std::forward<F>(f)(*dataPtr);
  }

  /**
   * @brief Executes a function with read-only access to chain data with writer guard
   * @tparam F Function type that operates on const chain data
   * @param cid Chain ID to access data for
   * @param writerGuard Writer mutex guard for synchronization
   * @param f Function to execute with const chain data
   * @return Result of the function execution
   */
  template <typename F>
  auto withConstData(flat::ChainId cid, std::unique_lock<folly::coro::Mutex> &writerGuard [[maybe_unused]], F &&f) {
    const auto &data = state_.getChain(cid)->mutableData;
    return std::forward<F>(f)(data);
  }

  /**
   * @brief Executes a coroutine handler with mutable access to chain data
   * @tparam F Coroutine handler type that operates on mutable chain data
   * @tparam R Result type of the coroutine handler
   * @tparam RR Non-coroutine result type
   * @param cid Chain ID to access data for
   * @param writerGuard Writer mutex guard for synchronization
   * @param f Coroutine handler to execute with mutable chain data
   * @return CoTask that completes when handler execution is done
   */
  template <typename F,
            typename R = std::invoke_result_t<F, EcWorkerChainData &>,
            typename RR = typename RemoveCoroutine<R>::type>
  auto withMutableData(flat::ChainId cid,
                       std::unique_lock<folly::coro::Mutex> &writerGuard [[maybe_unused]],
                       F &&f) -> CoTask<RR>
    requires(IsCoTaskV<R>)
  {
    state_.ensureChainExist(cid);
    auto &state = *state_.getChain(cid);
    if constexpr (std::is_void_v<RR>) {
      co_await std::forward<F>(f)(state.mutableData);
      state.sharedData.store(std::make_shared<const EcWorkerChainData>(state.mutableData), std::memory_order_release);
    } else {
      auto r = co_await std::forward<F>(f)(state.mutableData);
      state.sharedData.store(std::make_shared<const EcWorkerChainData>(state.mutableData), std::memory_order_release);
      co_return r;
    }
  }

  /**
   * @brief Executes a non-coroutine handler with mutable access to chain data
   * @tparam F Handler type that operates on mutable chain data
   * @tparam R Result type of the handler
   * @param cid Chain ID to access data for
   * @param writerGuard Writer mutex guard for synchronization
   * @param f Handler to execute with mutable chain data
   * @return Result of the handler execution
   */
  template <typename F, typename R = std::invoke_result_t<F, EcWorkerChainData &>>
  auto withMutableData(flat::ChainId cid, std::unique_lock<folly::coro::Mutex> &writerGuard [[maybe_unused]], F &&f)
    requires(!IsCoTaskV<R>)
  {
    state_.ensureChainExist(cid);
    auto &state = *state_.getChain(cid);
    if constexpr (std::is_void_v<R>) {
      std::forward<F>(f)(state.mutableData);
      state.sharedData.store(std::make_shared<const EcWorkerChainData>(state.mutableData), std::memory_order_release);
    } else {
      auto r = std::forward<F>(f)(state.mutableData);
      state.sharedData.store(std::make_shared<const EcWorkerChainData>(state.mutableData), std::memory_order_release);
      return r;
    }
  }

  /**
   * @brief Checks and starts resync coordinator for a chain if needed
   * @param cid Chain ID to start resync coordinator for
   * @param mid CR-EC mapping ID
   * @param nid Node ID
   */
  void checkAndStartResyncCoordinator(flat::ChainId cid, flat::CrEcMappingId mid, flat::NodeId nid);

  void removeTerminatedResyncCoordinator();

  /**
   * @brief Appends an event trace to the trace log
   * @param trace Event trace to append
   */
  void appendTraceLog(const EcWorkerEventTrace &trace) { eventTrace_.append(trace); }

  /**
   * @brief Gets the management client
   * @return Shared pointer to management client
   */
  std::shared_ptr<::hf3fs::client::MgmtdClient> getMgmtdClient();

  /**
   * @brief Gets the management client for server operations
   * @return Shared pointer to management client for server
   */
  std::shared_ptr<::hf3fs::client::MgmtdClientForServer> getMgmtdClientForServer();

  /**
   * @brief Gets the storage client
   * @return Shared pointer to storage client
   */
  std::shared_ptr<storage::client::StorageClient> getStorageClient();

  /**
   * @brief Gets user information for operations
   * @return User information structure
   */
  flat::UserInfo getUserInfo();

  /**
   * @brief Gets user information for storage requests
   * @return User information carrying the fixed EC worker uid
   */
  const flat::UserInfo &getStorageUserInfo() const { return storageUserInfo_; }

  /**
   * @brief Gets the RDMA buffer pool for reconstruction operations
   * @return Shared pointer to RDMA buffer pool
   */
  std::shared_ptr<net::RDMABufPool> getReconstructRdmabufPool();

  /**
   * @brief Gets the token bucket shared by all resync coordinators to cap reconstruct bandwidth
   * @return Reference to the reconstruct rate limiter
   */
  TokenBucketRateLimiter &getReconstructLimiter() { return reconstructLimiter_; }

  /**
   * @brief Gets backup disk configurations
   * @return Vector of backup disk configurations
   */
  std::vector<BackupDiskConfig> getBackupDisks();

  /**
   * @brief Gets the resync chain ID range
   * @return Pair of start and end chain IDs for resync
   */
  std::pair<uint64_t, uint64_t> getResyncChainIdRange();

  /**
   * @brief Gets the resync target ID range
   * @return Pair of start and end target IDs for resync
   */
  std::pair<uint64_t, uint64_t> getResyncTargetIdRange();

  /**
   * @brief Gets the key-value engine
   * @return Shared pointer to key-value engine
   */
  std::shared_ptr<kv::IKVEngine> getKvEngine() { return kvEngine_; }

  /**
   * @brief Gets the current node ID
   * @return Current node ID
   */
  flat::NodeId getNodeId();

  /**
   * @brief Checks if a target ID is an EC target
   * @param tid Target ID to check
   * @return True if the target ID is an EC target, false otherwise
   */
  bool isEcTargetId(flat::TargetId tid);

  /**
   * @brief Gets the EC worker configuration
   * @return Reference to EC worker configuration
   */
  const EcWorkerConfig &getConfig() { return config_; }

  Uuid id_ = Uuid::random();
  EcWorkerState state_;

  folly::coro::Mutex writerMutex_;
  // serializes backup disk selection and recovery target creation across resync coordinators.
  folly::coro::Mutex resyncDiskSelectMutex_;

  EcWorkerServer &server_;
  const EcWorkerConfig &config_;
  DynamicCoroutinesPool resyncCoordPool_;
  BackgroundRunner resyncRunner_;
  std::unordered_map<flat::ChainId, std::shared_ptr<ResyncCoordinator>> resyncCoordMap_;

 public:
  /**
   * @brief Creates a retry strategy for database operations
   * @return FDB retry strategy
   */
  kv::FDBRetryStrategy createRetryStrategy();

 private:
  /**
   * @brief Starts EC resync operations
   * @return CoTask that completes when resync is started
   */
  CoTask<void> startEcResync();

  /**
   * @brief Scans for EC tasks to process
   * @return CoTask that completes when scan is done
   */
  CoTask<void> scanEcTaskSync();

  struct ChainStats {
    uint64_t remainChunks;
    uint64_t newChunks;
  };
  CoTryTask<ChainStats> getStats(flat::ChainId chainId);

  /**
   * @brief Scans for garbage collection tasks
   * @return CoTask that completes when GC scan is done
   */
  CoTask<void> scanGc();

  CoTask<void> validateBlob();

  /**
   * @brief Gets EC chains that this node owns from routing information
   * @param routingInfo Routing information containing chain tables
   * @param crEcMapping CR-EC mapping information
   * @return Vector of chain ID and group index pairs that this node owns
   */
  std::vector<std::pair<flat::ChainId, uint32_t>> getEcChains(const flat::RoutingInfo &routingInfo,
                                                              const flat::CrEcMappingInfo &crEcMapping);
  std::vector<std::pair<flat::ChainId, std::vector<flat::ChainId>>> getCrEcChainGroups(
      const flat::RoutingInfo &routingInfo,
      const flat::CrEcMappingInfo &crEcMapping);

  /**
   * @brief Gets GC chains that this node owns from routing information
   * @param routingInfo Routing information containing chain tables
   * @param crEcMapping CR-EC mapping information
   * @return Vector of chain IDs that this node owns for GC operations
   */
  std::vector<flat::ChainId> getGcChains(const flat::RoutingInfo &routingInfo,
                                         const flat::CrEcMappingInfo &crEcMapping);

  /**
   * @brief Submits encode tasks for processing
   * @param metas Chunk metadata vector
   * @param crEcMapping CR-EC mapping information
   * @param chainId Chain ID for the tasks
   * @param groupIdx Group index for the tasks
   * @param maxQueue Maximum queue size for task submission
   * @return CoTask that returns the number of tasks actually queued
   */
  std::vector<std::shared_ptr<JobInfo>> getEncodeTasks(const storage::ChunkMetaVector &metas,
                                                       const flat::CrEcMappingInfo &crEcMapping,
                                                       flat::ChainId chainId,
                                                       uint32_t groupIdx,
                                                       int maxQueue);

  robin_hood::unordered_map<flat::ChainId, EcScanTracker> tracker_;
  robin_hood::unordered_map<flat::ChainId, UtcTime> lastTimestamp_;
  BackgroundRunner backgroundRunner_;
  std::shared_ptr<kv::HybridKvEngine> kvEngine_;
  flat::UserInfo userInfo_;
  flat::UserInfo storageUserInfo_;
  std::shared_ptr<EcExecutor> ecExecutor_;
  std::shared_ptr<net::RDMABufPool> reconstructRdmabufPool_;
  TokenBucketRateLimiter reconstructLimiter_;
  analytics::StructuredTraceLog<EcWorkerEventTrace> eventTrace_;
};
}  // namespace hf3fs::ec_worker::server
