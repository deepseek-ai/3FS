#pragma once

#include <atomic>
#include <folly/Synchronized.h>
#include <memory>

#include "analytics/StructuredTraceLog.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "fbs/gc_worker/SerdeService.h"
#include "gc_worker/protocol/EventLog.h"
#include "gc_worker/service/GcWorkerConfig.h"
#include "gc_worker/service/GcWorkerTypes.h"
#include "gc_worker/service/SyncingDiskTracker.h"

namespace hf3fs::gc_worker::server {

class GcWorkerServer;

/**
 * @brief Core GC worker operator.
 *
 * Manages the periodic GC scan loop via BackgroundRunner and
 * serves RPC queries for per-chain GC status.
 *
 * The actual GC scanning logic is delegated to GcScanner.
 */
class GcWorkerOperator {
 public:
  GcWorkerOperator(GcWorkerServer &server, const GcWorkerConfig &config);
  ~GcWorkerOperator();

  /// Returns per-disk observability snapshots with enriched per-chain GC status.
  GetDiskStatusRsp getDiskStatus(const GetDiskStatusReq &req) const;

  CoTask<void> stop();

 private:
  /// Returns (or creates) the shared status object for a chain.
  ChainStatusPtr getOrCreateChainStatus(flat::ChainId chainId);

  /// Replaces the full disk status snapshot (called from GcScanner after each scan cycle).
  void updateDiskStatus(std::vector<GcDiskStatus> disks);

  /// Appends a trace log event (called from GcScanner via callback).
  void appendTraceLog(const GcWorkerEventTrace &trace) { eventTrace_.append(trace); }

  /**
   * @brief Wrapper called by BackgroundRunner. Handles the enable_gc guard,
   * then delegates to GcScanner::scan().
   */
  CoTask<void> runScanCycle();

  /// Periodically reports per-chain GC duration to a ValueRecorder.
  CoTask<void> reportChainGcDuration();

  /// Attempts to mark a chain as in-progress. Returns true if successful (not already in-progress).
  bool tryMarkInProgress(flat::ChainId chainId);

  /// Removes a chain from the in-progress set.
  void clearInProgress(flat::ChainId chainId);

  /// Dump blob change log to parquet file
  bool dumpBlobChangeLog(const Path &filePath, const std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> &logs);

  /// process blob change log from GcScanner
  void processBlobChangeLog(std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> logs);

  GcWorkerServer &server_;
  const GcWorkerConfig &config_;

  /// Shared flag set to true before BackgroundRunner::stopAll() is called so
  /// that in-progress GcChainProcessor tasks can detect the shutdown early and
  /// abort after their current RPC completes, rather than running to
  /// completion (which can take many minutes).
  std::shared_ptr<std::atomic<bool>> stopping_;
  UtcTime lastWorkerGcTime_{};
  UtcTime lastDumpBlobChangeLogTime_{};
  BackgroundRunner backgroundRunner_;
  DynamicCoroutinesPool gcPool_;
  analytics::StructuredTraceLog<GcWorkerEventTrace> eventTrace_;
  SyncingDiskTracker syncingDiskTracker_;

  /// Per-chain GC status.  Each chain has its own Synchronized<GcChainSummary>
  /// shared with its GcChainProcessor via shared_ptr.  The outer map is only
  /// locked briefly to insert/lookup entries, never during chain processing.
  mutable folly::Synchronized<robin_hood::unordered_map<flat::ChainId, ChainStatusPtr>> chainStatusMap_;

  /// Per-disk observability snapshot, atomically replaced after each scan cycle.
  mutable folly::Synchronized<std::vector<GcDiskStatus>> diskStatusSnapshot_;

  /// blob change logs of all chains, dumped to disk when it reaches capacity.
  folly::Synchronized<std::vector<std::shared_ptr<std::vector<BlobChangeLog>>>> blobChangeLogBuffer_;
  hf3fs::Semaphore blobChangeLogDump_{1};

  /// Tracks chains currently being processed to prevent duplicate concurrent GC on the same chain.
  folly::Synchronized<robin_hood::unordered_set<flat::ChainId>> inProgressChains_;
};

}  // namespace hf3fs::gc_worker::server
