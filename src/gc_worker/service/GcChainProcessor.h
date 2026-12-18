#pragma once

#include "GcChainLocator.h"
#include "GcWorkerConfig.h"
#include "GcWorkerTypes.h"
#include "client/kvcache/KvCacheClient.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"

namespace hf3fs::gc_worker::server {

/**
 * @brief Deletion throughput plan for Phase 3 of one chain round.
 *
 * Boost mode engages when the chain must delete more bytes than its per-round
 * eviction budget (gc_evict_size_limit_per_chain).  It then scales the delete
 * batch size with the backlog ratio (see maxBatchRatio) and keeps several
 * conditional-remove batches in flight.  Without boost the plan is inactive and
 * exactly reproduces the serial gc_delete_batch_size loop.
 */
struct DeleteBoostPlan {
  bool active = false;
  size_t batchSize = 1;
  size_t concurrency = 1;
  /// Cap on how much the backlog ratio may enlarge the batch size; 1 when inactive.
  double maxBatchRatio = 1.0;
  /// Multiplier applied to gc_evict_size_limit_per_chain while active; 1 when inactive.
  double evictSizeLimitMultiplier = 1.0;

  /// Build the plan for one round.
  /// @param baseBatchSize       gc_delete_batch_size
  /// @param deleteCandidateSize Total size of the blobs marked for eviction
  /// @param evictSizeLimit      gc_evict_size_limit_per_chain (0 = unlimited)
  static DeleteBoostPlan make(uint32_t baseBatchSize,
                              uint64_t deleteCandidateSize,
                              uint64_t evictSizeLimit,
                              const GcDeleteBoostConfig &config);

  /// Per-round eviction budget: baseLimit scaled by evictSizeLimitMultiplier,
  /// saturating at the uint64 maximum.  Returns baseLimit when boost is inactive.
  uint64_t effectiveEvictSizeLimit(uint64_t baseLimit) const;
};

/**
 * @brief Time-of-day plan that enlarges the per-batch delete size.
 *
 * Unlike DeleteBoostPlan this does not depend on the eviction backlog: it applies
 * to every chain round that deletes blobs while gc_delete_batch_window is active.
 * The window is evaluated in the host's local time zone with a minute-level
 * inclusive start and exclusive end, and may wrap over midnight.
 */
struct DeleteBatchWindowPlan {
  bool active = false;
  uint32_t multiplier = 1;

  /// Evaluate the configured window at @param now for one chain round.
  static DeleteBatchWindowPlan make(UtcTime now, const GcDeleteBatchWindowConfig &config);

  /// @param baseBatchSize gc_delete_batch_size; multiplied when active,
  /// saturating at the uint32 maximum and never below 1.
  uint32_t effectiveBatchSize(uint32_t baseBatchSize) const;
};

/**
 * @brief Processes a single chain for GC using KvCacheClient.
 *
 * Three-phase algorithm:
 * 1. List configured and undefined tables from the head target.
 * 2. Merge access timestamps/counts from other serving targets for both groups.
 * 3. Compute access statistics, then sort by evictAge ascending (youngest first),
 *    apply gc_rules capacity/STATE idle limits and batch conditional delete via KvCacheClient::remove().
 *
 * Status (GcChainSummary) is written to ctx_.chainStatus at each phase boundary.
 */
class GcChainProcessor {
 public:
  GcChainProcessor(kvcache::KvCacheClient &kvCacheClient,
                   const std::vector<String> &tables,
                   const GcChainLocator &locator,
                   const GcWorkerConfig &config,
                   GcContext ctx)
      : kvCacheClient_(kvCacheClient),
        tables_(tables),
        locator_(locator),
        config_(config),
        ctx_(std::move(ctx)) {}

  /**
   * @brief Processes a single chain: lists blobs and evicts those that violate
   * the capacity budgets or STATE idle-time limits defined by gc_rules.
   * @param chainId The chain to process
   * @param capacityLimit Per-chain capacity limit in bytes
   */
  CoTask<void> processChain(flat::ChainId chainId, uint64_t capacityLimit);

  /// Zero out per-chain metrics (e.g. oldest_access_time) for a chain that is
  /// no longer a local head target.  Lightweight — no RPC, no coroutine needed.
  static void clearMetrics(flat::ChainId chainId, const std::vector<String> &tables);

 private:
  /** Phase 1: List all blobs from the head target across all tables. Returns false on abort.
   *  Stages counts, sizes, hotspot metadata and BlobEntry::hotspotIndex.
   *  Access statistics are computed in Phase 3 after merging replica metadata. */
  CoTask<bool> listBlobsFromHead(flat::ChainId chainId,
                                 BlobEntries &allBlobs,
                                 uint64_t &totalSize,
                                 robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &tableAccum);

  /** Phase 2: Merge access timestamps and counts from non-head serving targets.
   *  Returns false if any listBlobs call to a non-head target fails. */
  CoTask<bool> mergeAccessTimesFromOtherTargets(flat::ChainId chainId, BlobEntries &allBlobs);

  /** Phase 3: Single-pass rule-based eviction.  Oversized-root rules are derived
   *  from per-table hotspot data in tableAccum.  Final tableStats include hotspots. */
  CoTask<EvictResult> evictByRules(flat::ChainId chainId,
                                   BlobEntries &allBlobs,
                                   uint64_t capacityLimit,
                                   const robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &tableAccum);

  /** Flush one batch of pending evictions via conditional remove, grouped by table.
   *  Takes ownership of the batch so boosted waves can run several batches concurrently.
   *  Returns the per-batch result; entries are updated in place (removed flag, metrics). */
  CoTask<EvictResult> flushEvictBatch(flat::ChainId chainId, std::vector<BlobEntry *> entries);

  /** Await a wave of concurrent delete batches and merge their results. */
  static CoTask<EvictResult> mergeEvictWaves(std::vector<CoTask<EvictResult>> tasks);

  /** Run scanAndGC on a chain for all tables, paginating until exhausted. */
  CoTask<void> scanAndGcOnChain(flat::ChainId chainId);

  /** gc_delete_batch_size with gc_delete_batch_window applied at @param now. */
  uint32_t effectiveDeleteBatchSize(UtcTime now) const;

  /// Records an error into current_ and immediately pushes a status update.
  void recordError(String message);

  /// Report the oldest retained access time per table via ValueRecorder.
  void reportOldestAccessTime(flat::ChainId chainId);

  /// Pushes current_ to the status callback (if set).
  void reportStatus();

  kvcache::KvCacheClient &kvCacheClient_;
  const std::vector<String> &tables_;
  const GcChainLocator &locator_;
  const GcWorkerConfig &config_;
  GcContext ctx_;

  /// Accumulated status snapshot for the chain being processed.
  GcChainSummary current_;

  /// Previously reported table names, retained so disappeared tables' metrics can be zeroed.
  std::vector<String> previousTables_;

  /// Wall-clock time captured once at processChain() start, used for
  /// secondary timestamp validity checks throughout the scan cycle.
  UtcTime scanNow_;

  /// AccessTimestamp with both primary and secondary set to the scan start
  /// time (seconds).  Used as maxAccessTimestamp in conditional remove: if the
  /// blob was accessed after the scan started, the delete is rejected.
  storage::AccessTimestamp scanAccessTimestamp_;

  /// RelativeTime stamps for computing phase durations.
  RelativeTime listStart_;
  RelativeTime mergeStart_;
  RelativeTime gcStart_;
};

}  // namespace hf3fs::gc_worker::server
