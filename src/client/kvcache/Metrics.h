#pragma once

#include <array>

#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// KvApiType — enumerates all API entry points that use startTransactions
// ============================================================================

enum class KvApiType : uint8_t {
  kRead = 0,
  kCheck,
  kWrite,
  kRemoveForce,
  kRemoveCond,
  kListBlobs,
  kScanAndGC,
  kBgMigrate,     // DEPRECATED: migration scheme removed, no longer used
  kMigrateChain,  // DEPRECATED: migration scheme removed, no longer used
  kMigrate,       // per-blob EC group migration (implicit → per-blob)
  kInspect,
  kInjectGcChunkForTest,
  kCount  // sentinel, == array size
};

inline constexpr std::array<std::string_view, static_cast<size_t>(KvApiType::kCount)> kApiInstanceNames = {
    "read",
    "check",
    "write",
    "removeForce",
    "removeCond",
    "listBlobs",
    "scanAndGC",
    "bgMigrate",
    "migrateChain",
    "migrate",
    "inspect",
    "injectGcChunkForTest",
};

// ============================================================================
// Tag helpers
// ============================================================================

// ============================================================================
// KvChunkMetricType — enum index for chunk-level IO metrics (avoids string comparisons)
// ============================================================================

enum class KvChunkMetricType : uint8_t {
  kData = 0,
  kMeta = 1,
  kGc = 2,
  kEcFrag = 3,
  kOther = 4,
  kCount = 5,
};

/// Map chunkId first byte to metric type enum (O(1), no string comparison).
inline KvChunkMetricType kvChunkMetricType(const storage::ChunkId &chunkId) {
  if (chunkId.data().empty()) return KvChunkMetricType::kOther;
  switch (static_cast<storage::ChunkIdPrefix>(chunkId.data()[0])) {
    case storage::ChunkIdPrefix::KvData:
      return KvChunkMetricType::kData;
    case storage::ChunkIdPrefix::KvMeta:
      return KvChunkMetricType::kMeta;
    case storage::ChunkIdPrefix::KvGC:
      return KvChunkMetricType::kGc;
    case storage::ChunkIdPrefix::KvEC:
      return KvChunkMetricType::kEcFrag;
    default:
      return KvChunkMetricType::kOther;
  }
}

/// Return the chunk type string for the given chunkId (used as "tag" value).
inline std::string_view kvChunkTypeStr(const storage::ChunkId &chunkId) {
  if (chunkId.data().empty()) {
    return "other";
  }
  switch (static_cast<storage::ChunkIdPrefix>(chunkId.data()[0])) {
    case storage::ChunkIdPrefix::KvData:
      return "data";
    case storage::ChunkIdPrefix::KvMeta:
      return "meta";
    case storage::ChunkIdPrefix::KvGC:
      return "gc";
    case storage::ChunkIdPrefix::KvEC:
      return "ecFrag";
    default:
      return "other";
  }
}

/// Build errorTagSet: add statusCode to an existing TagSet.
inline monitor::TagSet errorTagSet(const monitor::TagSet &tagSet, status_code_t code) {
  return tagSet.newTagSet(monitor::TagKey::kStatusCode, std::string(StatusCode::toString(code)));
}

// ============================================================================
// IOTagCache — pre-built TagSet cache for IO step and chunk type metrics
// ============================================================================

/// Bundles a callerInfo string with its pre-built TagSet so callers pass one reference.
struct IOStepTag {
  std::string_view callerInfo;
  monitor::TagSet tagSet;
};

/// Caches all TagSets needed for Layer 4a (IO step) and Layer 4b (chunk type) metrics.
/// All callerInfo and chunk type values are compile-time constants — each is a named field.
struct IOTagCache {
  /// Construct from a base opTagSet (which has {instance, uid}).
  static IOTagCache create(const monitor::TagSet &opTagSet);

  /// Base tag set {instance=<api>, uid=<table>} — used for Layer 2/3 metrics.
  monitor::TagSet opTagSet;

  // Layer 4a: IO step tags — {callerInfo, {instance, uid, tag=<callerInfo>}}
  IOStepTag readCR;
  IOStepTag readEC;
  IOStepTag readECFullScan;
  IOStepTag cleanupBlob;
  IOStepTag writeCR;
  IOStepTag writeEC_start;
  IOStepTag writeEC_commit;
  IOStepTag writeEC_frags;
  IOStepTag writeEC_fragsRetry;
  IOStepTag removeCond_CR;
  IOStepTag removeCond_EC;
  IOStepTag removeForce_startGC;
  IOStepTag removeForce_CR;
  IOStepTag removeForce_EC;
  IOStepTag gc_removeFrags;
  IOStepTag gc_ownershipCheck;
  IOStepTag gc_removeFragsRetry;
  IOStepTag gc_removeGC;
  IOStepTag scanGC_markStarted;
  IOStepTag reconstruct_readMeta;
  IOStepTag reconstruct_writeFrags;
  IOStepTag migrate_start;
  IOStepTag migrate_commit;
  IOStepTag inspectEC;
  IOStepTag injectGcChunk_delMeta;
  IOStepTag injectGcChunk;

  // Layer 4b: chunk type tags — {instance, uid, tag=<chunkType>}
  monitor::TagSet chunkTags[static_cast<size_t>(KvChunkMetricType::kCount)];

  /// Get cached chunk tag by enum index (O(1) array access).
  const monitor::TagSet &chunkTag(KvChunkMetricType type) const { return chunkTags[static_cast<size_t>(type)]; }
};

// ============================================================================
// ChunkIOAccumulator — batches chunk-level IO metrics across IO steps
// ============================================================================

/// Accumulates io_{read,write}_{chunks,bytes} across all IO steps within a
/// single transaction attempt, then flushes once via flush(). This reduces
/// addSample calls from O(IO_steps * chunk_types) to O(chunk_types).
struct ChunkIOAccumulator {
  static constexpr int kNumTypes = static_cast<int>(KvChunkMetricType::kCount);

  struct Stats {
    int64_t chunks = 0;
    int64_t bytes = 0;
  };

  Stats read[kNumTypes]{};
  Stats write[kNumTypes]{};

  void addRead(KvChunkMetricType type, int64_t chunks, int64_t bytes) {
    auto &s = read[static_cast<int>(type)];
    s.chunks += chunks;
    s.bytes += bytes;
  }

  void addWrite(KvChunkMetricType type, int64_t chunks, int64_t bytes) {
    auto &s = write[static_cast<int>(type)];
    s.chunks += chunks;
    s.bytes += bytes;
  }

  void reset() { *this = {}; }

  /// Emit accumulated metrics and reset.
  void flush(const IOTagCache &cache);
};

// ============================================================================
// Layer 1: User API metrics
// ============================================================================

extern monitor::LatencyRecorder overall_latency;
extern monitor::DistributionRecorder batch_size;
extern monitor::DistributionRecorder blob_data_size;  // write only

extern monitor::CountRecorder num_ops;
extern monitor::CountRecorder num_blobs;
extern monitor::CountRecorder num_failed_blobs;
extern monitor::CountRecorder data_bytes;

// ============================================================================
// Layer 2: Transaction metrics
// ============================================================================

extern monitor::LatencyRecorder txn_latency;

extern monitor::CountRecorder num_txn_retries;
extern monitor::CountRecorder num_txn_retry_errors;

// ============================================================================
// Layer 3: Intra-transaction path metrics
// ============================================================================

// Read path
extern monitor::CountRecorder num_read_cr;
extern monitor::CountRecorder num_read_ec;
extern monitor::CountRecorder num_read_ec_full_scan;
extern monitor::CountRecorder num_ec_reconstruct;
extern monitor::CountRecorder num_ec_reconstruct_needed;
extern monitor::CountRecorder num_ec_decoded;
extern monitor::CountRecorder num_ec_decoded_bytes;
extern monitor::CountRecorder num_ec_reconstruct_bytes;
extern monitor::CountRecorder num_ec_cannot_reconstruct;
extern monitor::CountRecorder num_blob_not_found;

// Reconstruct-on-read skips (deadline / bandwidth / disabled by enable_reconstruct_on_read)
extern monitor::CountRecorder num_reconstruct_skipped_deadline;
extern monitor::CountRecorder num_reconstruct_skipped_bandwidth;
extern monitor::CountRecorder num_reconstruct_skipped_disabled;
// [DEPRECATED] migration-on-read deadline skip (scheme removed, kept for compatibility)
extern monitor::CountRecorder num_migrate_skipped_deadline;
extern monitor::CountRecorder num_cleanup_skipped_deadline;

// Write path
extern monitor::CountRecorder num_write_cr;
extern monitor::CountRecorder num_write_ec;
extern monitor::CountRecorder num_overwrite;
extern monitor::CountRecorder num_overwrite_skipped;
extern monitor::CountRecorder num_tolerated_frag_failures;
extern monitor::CountRecorder num_chain_unavailable;

// Remove path
extern monitor::CountRecorder num_remove_cr;
extern monitor::CountRecorder num_remove_ec;
extern monitor::CountRecorder num_remove_not_found;
extern monitor::CountRecorder num_remove_stale;
extern monitor::CountRecorder num_remove_force_access_protected;
extern monitor::CountRecorder num_remove_skipped_in_progress;
extern monitor::LatencyRecorder remove_secondary_age;

// GC / EC fragment cleanup path (no instance tag — shared across multiple callers)
extern monitor::CountRecorder num_gc_started;
extern monitor::CountRecorder num_gc_frag_remove_ok;
extern monitor::CountRecorder num_gc_frag_etag_retry;
extern monitor::CountRecorder num_gc_frag_remove_failed;
extern monitor::CountRecorder num_gc_completed;

// GC scan path (scanAndGC)
extern monitor::CountRecorder num_gc_scan_processed;  // GcChunks fully cleaned per scan call
extern monitor::CountRecorder num_gc_scan_skipped;    // GcChunks skipped (writer still active)
extern monitor::CountRecorder num_gc_scan_failed;     // GcChunks where cleanup failed

// per-blob EC group migration path (migrate)
extern monitor::CountRecorder num_pbmigrate_done;                   // migration committed
extern monitor::CountRecorder num_pbmigrate_skipped_active_writer;  // skipped: a GcChunk is present
extern monitor::CountRecorder num_pbmigrate_skipped_identical;      // skipped: new chains == old chains
extern monitor::CountRecorder num_pbmigrate_skipped_overlap;        // skipped: new chains overlap old chains
extern monitor::CountRecorder num_pbmigrate_failed;                 // migration failed (fragment write / commit)

// DEPRECATED: all migration metrics (migration scheme removed, kept for compatibility)
extern monitor::CountRecorder num_migrate_triggered;
extern monitor::CountRecorder num_migrate_cr;
extern monitor::CountRecorder num_migrate_ec;
extern monitor::CountRecorder num_migrate_skipped_exists;
extern monitor::CountRecorder num_migrate_skipped_in_progress;
extern monitor::CountRecorder num_migrate_skipped_conflict;
extern monitor::CountRecorder num_migrate_pool_full;
extern monitor::CountRecorder num_migrate_failed;
extern monitor::CountRecorder num_read_from_migration_source;
extern monitor::CountRecorder num_active_migrate_migrated;
extern monitor::CountRecorder num_active_migrate_skipped;
extern monitor::CountRecorder num_active_migrate_filtered;
extern monitor::CountRecorder num_active_migrate_read_failed;
extern monitor::CountRecorder num_active_migrate_write_failed;

// ============================================================================
// Layer 4a: IO step metrics  (tag = callerInfo)
// ============================================================================

extern monitor::LatencyRecorder io_latency;
extern monitor::DistributionRecorder io_num_ops;
extern monitor::CountRecorder io_failed_ops;

// ============================================================================
// Layer 4b: Chunk-level IO metrics  (tag = chunk type)
// ============================================================================

extern monitor::CountRecorder io_read_chunks;
extern monitor::CountRecorder io_read_bytes;
extern monitor::CountRecorder io_write_chunks;
extern monitor::CountRecorder io_write_bytes;
extern monitor::CountRecorder io_read_failed;
extern monitor::CountRecorder io_write_failed;

// ============================================================================
// Layer 5: Meta size
// ============================================================================

extern monitor::DistributionRecorder meta_size;

}  // namespace hf3fs::kvcache
