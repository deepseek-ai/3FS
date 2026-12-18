#pragma once

#include <atomic>
#include <memory>

#include "GcChainLocator.h"
#include "GcWorkerConfig.h"
#include "GcWorkerTypes.h"
#include "SyncingDiskTracker.h"
#include "client/mgmtd/MgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Coroutine.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "fbs/gc_worker/SerdeService.h"
#include "gc_worker/protocol/EventLog.h"

namespace hf3fs::gc_worker::server {

/**
 * @brief Executes a single GC scan cycle: discovers local chains, computes capacity
 * limits, and dispatches per-chain processing concurrently via a DynamicCoroutinesPool.
 */
class GcScanner {
 public:
  struct Dependencies {
    std::shared_ptr<::hf3fs::client::MgmtdClient> mgmtdClient;
    std::shared_ptr<storage::client::StorageClient> storageClient;  // for spaceInfo queries
    std::shared_ptr<kvcache::KvCacheClient> kvCacheClient;          // for listing and removing blobs
    std::vector<String> tables;                                     // from the KvCacheClient effective snapshot
    /// Mapping from ChainTableId to the set of table names that belong to it.
    /// Used to choose configured tables per chain. Chain discovery and unknown-table
    /// scanning also cover chains with no configured tables.
    robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> chainTableToTables;
    flat::NodeId nodeId;
    String hostname;
    const SyncingDiskTracker *syncingDiskTracker = nullptr;
    /// Tables reported by previous scans, including chains no longer in routing.
    robin_hood::unordered_map<flat::ChainId, std::vector<String>> previousTablesByChain;
  };

  /// Grouped callbacks passed from GcWorkerOperator into the scanner.
  struct Callbacks {
    std::function<void(const GcWorkerEventTrace &)> traceLogCb;
    std::function<ChainStatusPtr(flat::ChainId)> getChainStatus;
    std::function<bool(flat::ChainId)> tryMarkInProgress;
    std::function<void(flat::ChainId)> clearInProgress;
    std::function<void(std::vector<GcDiskStatus>)> diskStatusCb;
    std::function<void(std::vector<std::shared_ptr<std::vector<BlobChangeLog>>>)> processBlobChangeLog;
  };

  GcScanner(const GcWorkerConfig &config,
            Dependencies deps,
            DynamicCoroutinesPool &pool,
            std::shared_ptr<std::atomic<bool>> stopping,
            UtcTime lastWorkerGcTime,
            UtcTime currentWorkerGcTime,
            Callbacks callbacks)
      : config_(config),
        deps_(std::move(deps)),
        pool_(pool),
        stopping_(std::move(stopping)),
        lastWorkerGcTime_(lastWorkerGcTime),
        currentWorkerGcTime_(currentWorkerGcTime),
        cb_(std::move(callbacks)) {}

  /**
   * @brief Runs one full GC scan cycle.
   * Discovers local chains, dispatches per-chain GC work into the coroutine
   * pool for concurrent processing, and waits for all tasks to complete.
   */
  CoTask<void> scan();

 private:
  const GcWorkerConfig &config_;
  Dependencies deps_;
  DynamicCoroutinesPool &pool_;
  std::shared_ptr<std::atomic<bool>> stopping_;
  UtcTime lastWorkerGcTime_;
  UtcTime currentWorkerGcTime_;
  Callbacks cb_;
};

}  // namespace hf3fs::gc_worker::server
