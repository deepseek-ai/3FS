#pragma once

#include "common/serde/Serde.h"
#include "common/serde/SerdeHelper.h"
#include "common/serde/Service.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::gc_worker {

struct GcWorkerReq {
  SERDE_STRUCT_FIELD(message, String{});
};

struct GcWorkerRsp {
  SERDE_STRUCT_FIELD(message, String{});
};

/// A TDigest-based distribution: min, percentiles, and max.
struct Distribution {
  SERDE_STRUCT_FIELD(min, float{0});
  SERDE_STRUCT_FIELD(p25, float{0});
  SERDE_STRUCT_FIELD(p50, float{0});
  SERDE_STRUCT_FIELD(p75, float{0});
  SERDE_STRUCT_FIELD(p90, float{0});
  SERDE_STRUCT_FIELD(p99, float{0});
  SERDE_STRUCT_FIELD(max, float{0});
};

struct HotspotEntry {
  SERDE_STRUCT_FIELD(root, String{});
  SERDE_STRUCT_FIELD(blobCount, uint64_t{0});
  SERDE_STRUCT_FIELD(totalSize, uint64_t{0});
  SERDE_STRUCT_FIELD(user, String{});
  SERDE_STRUCT_FIELD(ageDistribution, Distribution{});
  SERDE_STRUCT_FIELD(accessCountDistribution, Distribution{});
  /// Fraction in [0, 1] of this hotspot's blobs whose merged accessCount is
  /// zero. Zero when the hotspot has no samples.
  SERDE_STRUCT_FIELD(zeroAccessCountRatio, float{0});
};

/// Per-chain GC processing state, updated at each phase boundary.
enum class GcChainState : uint8_t {
  IDLE = 0,      // waiting for the next scan cycle
  LISTING = 1,   // Phase 1: listing blobs from the head target
  MERGING = 2,   // Phase 2: merging access timestamps from other serving targets
  EVICTING = 3,  // Phase 3: evicting LRU blobs
};

/// Per-table blob count and size within a chain.
struct GcTableStats {
  SERDE_STRUCT_FIELD(table, String{});
  SERDE_STRUCT_FIELD(blobCount, uint64_t{0});
  SERDE_STRUCT_FIELD(totalSize, uint64_t{0});
  /// The oldest effective access time among retained blobs for this table.
  /// Zero if no blobs are retained.  Tells how far back the cache is effective.
  SERDE_STRUCT_FIELD(oldestAccessTime, UtcTime{});
  /// The newest effective access time among retained blobs for this table.
  SERDE_STRUCT_FIELD(newestAccessTime, UtcTime{});
  /// Blob count grouped by blob size (bytes).  Key = blob size, value = count.
  /// Typically only a few distinct sizes exist (e.g. 2MB, 4MB).
  SERDE_STRUCT_FIELD(blobCountBySize, (robin_hood::unordered_map<uint64_t, uint64_t>{}));
  /// Top-K hotspot root keys for this table, ranked by blob count.
  /// Controlled by gc_worker.hotspot_topk config; empty when topk=0.
  SERDE_STRUCT_FIELD(hotspots, std::vector<HotspotEntry>{});
  /// Distribution (seconds) of each blob's (accessTime - createTime) for this
  /// table.  This represents how long a blob had already existed at the moment
  /// it was last reused (accessed), i.e. the blob's "reuse age".
  /// MIN/P25/P50/P75/P90/P99/MAX, seconds, 1 decimal.
  SERDE_STRUCT_FIELD(reuseAgeDistribution, Distribution{});
  /// Reuse age for STATE blobs with merged accessCount > 0, using only the
  /// merged primary timestamp: max(primaryAccessTime - createTime, 0).
  /// Missing createTime contributes zero. Same units/quantiles as above;
  /// zero distribution when no STATE blobs qualify.
  SERDE_STRUCT_FIELD(stateReuseAgeDistribution, Distribution{});
  /// Distribution of the merged accessCount over all scanned blobs of this
  /// table, including blobs never accessed on any replica (count 0).
  /// MIN/P25/P50/P75/P90/P99/MAX, 1 decimal; zero distribution when the table
  /// has no scanned blobs.
  SERDE_STRUCT_FIELD(accessCountDistribution, Distribution{});
  /// Fraction in [0, 1] of this table's scanned blobs whose merged accessCount
  /// is zero. Zero when the table has no scanned blobs. Unlike percentiles this
  /// is an exact count ratio, so it does not lose the never-accessed share.
  SERDE_STRUCT_FIELD(zeroAccessCountRatio, float{0});
  /// Number of scanned blobs that contributed to accessCountDistribution and
  /// zeroAccessCountRatio, i.e. the ratio's denominator. Unlike blobCount it is
  /// not reduced by eviction, so consumers can merge ratios across chains as a
  /// sample-count weighted mean. Zero when the table has no scanned blobs.
  SERDE_STRUCT_FIELD(accessCountSamples, uint64_t{0});
};

/// Per-chain summary within a disk, exposed via the getDiskStatus RPC.
/// For local-head chains, all fields are populated from the GC status map;
/// for non-head chains, only chainId and isLocalHead are meaningful.
struct GcChainSummary {
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  /// Whether this chain's head target is on the current host.
  SERDE_STRUCT_FIELD(isLocalHead, bool{false});

  // --- GC status fields (populated for local-head chains) ---

  /// Current processing state (idle / listing / merging / evicting).
  SERDE_STRUCT_FIELD(state, GcChainState{GcChainState::IDLE});
  /// Wall-clock time when the current (or last) scan started (Phase 1 begins).
  SERDE_STRUCT_FIELD(scanStartTime, UtcTime{});
  /// Number of blobs on this chain found during the last Phase 1 scan.
  SERDE_STRUCT_FIELD(totalBlobs, uint64_t{0});
  /// Total blob size in bytes found during the last Phase 1 scan.
  SERDE_STRUCT_FIELD(totalSize, uint64_t{0});
  /// Per-table statistics, populated in Phase 3 after merging replica access metadata.
  SERDE_STRUCT_FIELD(tableStats, std::vector<GcTableStats>{});
  /// Per-chain capacity limit in bytes (computed from disk space and EC scaling).
  SERDE_STRUCT_FIELD(capacityLimit, uint64_t{0});
  /// How long Phase 1 (list blobs from head target) took, in milliseconds.
  SERDE_STRUCT_FIELD(lastListDurationMs, int64_t{0});
  /// How long Phase 2 (merge access times from other targets) took, in milliseconds.
  SERDE_STRUCT_FIELD(lastMergeDurationMs, int64_t{0});
  /// Wall-clock time when Phase 3 (eviction) started in the last cycle.
  /// Zero if no eviction was needed.
  SERDE_STRUCT_FIELD(lastGcStartTime, UtcTime{});
  /// How long Phase 3 (LRU eviction) took, in milliseconds.
  SERDE_STRUCT_FIELD(lastGcDurationMs, int64_t{0});
  /// Number of blobs evicted (deleted) in the last eviction round.
  SERDE_STRUCT_FIELD(evictedBlobs, uint64_t{0});
  /// Bytes evicted in the last eviction round.
  SERDE_STRUCT_FIELD(evictedSize, uint64_t{0});
  /// Blobs skipped (etag/accessTimestamp mismatch, i.e. modified since scan) in the last round.
  SERDE_STRUCT_FIELD(skippedBlobs, uint64_t{0});
  /// Wall-clock time when the last GC cycle (processChain) completed.
  SERDE_STRUCT_FIELD(lastGcTime, UtcTime{});
  /// Most recent error message encountered during this chain's processing.
  SERDE_STRUCT_FIELD(lastError, String{});
  /// When the most recent error occurred.
  SERDE_STRUCT_FIELD(lastErrorTime, UtcTime{});
  /// Whether boost mode engaged in the last round because the bytes marked for
  /// eviction exceeded gc_evict_size_limit_per_chain.
  SERDE_STRUCT_FIELD(deleteBoostActive, bool{false});
  /// Effective delete batch size used by boost mode (base batch scaled by the
  /// capped backlog ratio); 0 when not boosted.
  SERDE_STRUCT_FIELD(deleteBoostBatchSize, uint32_t{0});
  /// Number of concurrent conditional-remove batches used by boost mode;
  /// 0 when not boosted.
  SERDE_STRUCT_FIELD(deleteBoostConcurrency, uint32_t{0});
  /// Per-round eviction budget used by boost mode after applying
  /// evict_size_limit_multiplier; 0 when not boosted.
  SERDE_STRUCT_FIELD(deleteBoostEvictSizeLimit, uint64_t{0});
  /// Backlog-ratio cap applied to the base delete batch size by boost mode
  /// (gc_delete_boost.max_batch_ratio); 0 when not boosted.
  SERDE_STRUCT_FIELD(deleteBoostMaxBatchRatio, double{0});
  // NOTE: binary serde is append-only — a reader stops after the fields it knows.
  // Always add new fields at this tail; inserting one earlier makes older
  // gc_workers/admin CLIs misparse the whole response.
};

/// Per-disk GC observability snapshot exposed via the getDiskStatus RPC.
struct GcDiskStatus {
  /// Storage node ID that owns this disk.
  SERDE_STRUCT_FIELD(nodeId, flat::NodeId{});
  /// Zero-based index of this disk within the storage node (order from SpaceInfo).
  SERDE_STRUCT_FIELD(diskIndex, uint32_t{0});
  /// Filesystem path of the disk (e.g. "/data/disk0"), from SpaceInfo::path.
  SERDE_STRUCT_FIELD(diskPath, String{});
  /// Total disk capacity in bytes.
  SERDE_STRUCT_FIELD(diskCapacity, uint64_t{0});
  /// Free space in bytes.
  SERDE_STRUCT_FIELD(diskFree, uint64_t{0});
  /// Total number of distinct CR chains that have at least one target on this disk.
  SERDE_STRUCT_FIELD(totalChains, uint32_t{0});
  /// Number of CR chains whose head target is on this disk (i.e. GC-owned by this worker).
  SERDE_STRUCT_FIELD(localHeadChains, uint32_t{0});
  /// Sum of usedSize for all EC targets on this disk, from routing info.
  /// Provides a direct measure of how much space EC data occupies on the disk.
  SERDE_STRUCT_FIELD(ecTargetUsedSize, uint64_t{0});
  /// Per-chain summaries for chains whose head target is on this disk.
  SERDE_STRUCT_FIELD(chains, std::vector<GcChainSummary>{});
  /// When this disk snapshot was last updated.
  SERDE_STRUCT_FIELD(lastUpdateTime, UtcTime{});
};

struct GetDiskStatusReq {
  // Optional filter: if non-empty, only return status for these node IDs.
  SERDE_STRUCT_FIELD(nodeIds, std::vector<flat::NodeId>{});
};

struct GetDiskStatusRsp {
  SERDE_STRUCT_FIELD(disks, std::vector<GcDiskStatus>{});
};

SERDE_SERVICE(GcWorkerSerde, 0xF1) {
  // Read-only methods (callable under the read-only whitelist): echo(1) and
  // getDiskStatus(3) are side-effect-free status queries (used by admin_cli).
  // Other methods not listed default to write.
  static constexpr auto kReadonlyMethodIds = std::array<uint16_t, 2>{1, 3};

  SERDE_SERVICE_METHOD(echo, 1, GcWorkerReq, GcWorkerRsp);
  // Method ID 2 was getGcStatus, removed in favor of enriched getDiskStatus.
  SERDE_SERVICE_METHOD(getDiskStatus, 3, GetDiskStatusReq, GetDiskStatusRsp);
};

}  // namespace hf3fs::gc_worker
