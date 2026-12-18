#pragma once

#include <array>
#include <folly/small_vector.h>
#include <utility>

#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv {

// ============================================================================
// BlobKvStepType — enumerates per-step latency tags (put flow)
// ============================================================================

enum class BlobKvStepType : uint8_t {
  kPack = 0,
  kPending,
  kHddWrite,
  kPublish,
  kClose,
  // get flow
  kSsdRead,
  kHddRead,
  // delete flow
  kDelete,
  kCount  // sentinel
};

inline constexpr std::array<std::string_view, static_cast<size_t>(BlobKvStepType::kCount)> kStepNames = {
    "pack",
    "pending",
    "hdd_write",
    "publish",
    "close",
    "ssd_read",
    "hdd_read",
    "delete",
};

// ============================================================================
// BlobKvTagCache — pre-built TagSets to avoid runtime string allocations
// ============================================================================

struct BlobKvTagCache {
  static BlobKvTagCache create();

  // Step tags — {tag=<step>}
  monitor::TagSet step[static_cast<size_t>(BlobKvStepType::kCount)];

  const monitor::TagSet &stepTag(BlobKvStepType type) const { return step[static_cast<size_t>(type)]; }
};

/// Global tag cache singleton (initialized on first access).
const BlobKvTagCache &tagCache();

// ============================================================================
// Layer 1: User API metrics
// ============================================================================

/// End-to-end latency per API call. instance={put,get,get_meta,blob_read,blob_write,delete}, tag=<table UUID>.
extern monitor::LatencyRecorder overall_latency;

/// Number of request slots in each batch, including superseded duplicates.
extern monitor::DistributionRecorder batch_size;

/// Blob data size distribution (put and blob_write, per-blob).
extern monitor::DistributionRecorder blob_data_size;

/// API calls, including empty and rejected batches.
extern monitor::CountRecorder num_ops;

/// Submitted request slots, not unique or successfully published keys.
extern monitor::CountRecorder num_blobs;

/// Failed request slots, with the same API/table tags plus statusCode.
extern monitor::CountRecorder num_failed_blobs;

/// Logical bytes actually published (put, blob_write, excluding duplicates/LWW skips) or returned (get, blob_read).
/// Tag: instance={put,get,blob_read,blob_write}
extern monitor::CountRecorder data_bytes;

// ============================================================================
// Layer 2: Per-step latency
// ============================================================================

/// Per-step latency. Tag: tag={pack,pending,hdd_write,publish,close,ssd_read,hdd_read,delete}
extern monitor::LatencyRecorder step_latency;

// ============================================================================
// Layer 3: Pack & space metrics
// ============================================================================

/// Actual data bytes in each packed chunk (excluding footer).
extern monitor::DistributionRecorder chunk_data_bytes;

/// Number of blobs packed into each chunk.
extern monitor::DistributionRecorder chunk_num_blobs;

/// Number of packed chunks produced per accepted batchPut call.
extern monitor::DistributionRecorder num_chunks_per_batch;

/// Actual TailRecord footer wire bytes per chunk (budgeted against footer_reserved).
extern monitor::DistributionRecorder footer_used_bytes;

// ============================================================================
// Layer 4: Failure & conflict counters
// ============================================================================

/// Allocation write failures. Tag: statusCode=<code>
extern monitor::CountRecorder pending_write_failed;

/// Physical HDD write failures. Tag: statusCode=<code>
extern monitor::CountRecorder hdd_write_failed;

/// KeyRecord publication failures. Tag: statusCode=<code>
extern monitor::CountRecorder publication_failed;

/// Write groups whose Allocation stays unclosed: a request's publication was uncertain or the closure write failed.
/// Maintenance handles them like Allocations from older writers. Does not fail a published value.
extern monitor::CountRecorder allocation_unclosed;

/// New chunk UUIDs chosen by placement, by how: instance={balanced,all_above_emergency,no_sample}.
/// no_sample: Headroom placement is active but has no recent disk usage sample, so the UUID is plain random.
extern monitor::CountRecorder placement_decisions;
/// Disk usage samples taken for placement, storage nodes that failed to report, and chains left unmeasured.
extern monitor::CountRecorder placement_samples;
extern monitor::CountRecorder placement_sample_failed_nodes;
extern monitor::CountRecorder placement_sample_unmeasured_chains;

enum class PlacementOutcome : uint8_t {
  kBalanced = 0,           // Chosen by headroom weighting below emergency_threshold.
  kAllAboveEmergency = 1,  // Every candidate was at or above emergency_threshold; picked lowest usage.
  kNoSample = 2,           // Headroom active, but no valid sample within maxSampleAge; picked random UUIDs.
};

/// Pre-built static TagSet for each placement outcome, and batched counter helper.
const monitor::TagSet &placementOutcomeTag(PlacementOutcome outcome);
void recordPlacementDecisions(PlacementOutcome outcome, int64_t count);

/// RemoveRef hints persisted, dropped, or failed; not removed references.
extern monitor::CountRecorder remove_ref_written;
extern monitor::CountRecorder remove_ref_dropped;
extern monitor::CountRecorder remove_ref_failed;

/// Attempted KeyStore value size (bytes). instance={meta,pending,candidate}; Catalog uses meta.
/// Values above 4 KiB use external SSD storage.
extern monitor::DistributionRecorder keystore_value_bytes;

/// Attempts using external SSD storage, not successful writes or allocated bytes.
/// Tag: instance={meta,pending,candidate}.
extern monitor::CountRecorder keystore_value_non_inline;

/// Writes whose response was lost and whose storage retry conflicted with the write's own revision;
/// reported as committed. Tag: instance={meta,pending,candidate}.
extern monitor::CountRecorder keystore_replayed_commit;

/// SSD read failures (get path). Tag: statusCode=<code>
extern monitor::CountRecorder ssd_read_failed;

/// HDD read failures (get path). Tag: statusCode=<code>
extern monitor::CountRecorder hdd_read_failed;

/// Key not found during batchGet.
extern monitor::CountRecorder num_not_found;

/// GET found a value's Blob missing (kChunkNotFound) and re-read its KeyRecord once. io = changed (the new value
/// is read once more; counted before that read, so it may still fail), tombstone (the key no longer exists) or
/// unchanged (kDataCorruption: the current record points at missing data). Not counted when the re-read decides
/// nothing (it fails, or the new values do not fit max_batch_get_bytes beside the values already read).
extern monitor::CountRecorder get_reread;

/// Live values replaced with tombstones by DELETE; no physical data is reclaimed here.
extern monitor::CountRecorder num_deleted;

/// Keys absent/already deleted during batchDelete (found=false).
extern monitor::CountRecorder num_delete_not_found;

// ============================================================================
// Layer 5: Batch buffer allocation metrics
// ============================================================================

/// Rounds each physical write/read buffer waited before allocation
/// (0 = first try). One sample per allocated buffer.
extern monitor::DistributionRecorder batch_buf_rounds;

/// Physical write/read buffers not allocated before the operation deadline.
extern monitor::CountRecorder batch_buf_exhausted;

// ============================================================================
// Layer 6: Maintenance metrics
// ============================================================================

// Main metrics use tag=<table UUID>, instance=<API or maintenance work>.
// Step/KeyStore/packing metrics remain process-level diagnostics.
inline constexpr std::string_view kPutApi = "put";
inline constexpr std::string_view kDeleteApi = "delete";
inline constexpr std::string_view kPurgeWork = "purge";

monitor::TagSet tableMetricTag(Uuid table, std::string_view instance);

namespace maintenance {
struct CandidatePassResult;
struct CompactionResult;
struct PendingBacklog;
}  // namespace maintenance
struct TableStatsRecord;
struct LeakSweepProgress;

// Counters are interval deltas. io identifies the counted item, not a physical IO operation.
extern monitor::CountRecorder maintenance_items;
extern monitor::CountRecorder maintenance_issues;
extern monitor::ValueRecorder maintenance_last_progress_seconds;
// Completed scan observations, including zero. Not additive counters or live disk measurements.
extern monitor::DistributionRecorder table_stats;
// One sample per completed Candidate sweep, including zero: fully retired Candidates left in place, and the longest
// wait among them since their zero observation, in seconds.
extern monitor::DistributionRecorder reclaim_backlog;
extern monitor::DistributionRecorder reclaim_oldest_age_seconds;
// In-memory fast-reclaim hint queue depth (sampled per FastReclaim poll) and overflow drop counter.
extern monitor::DistributionRecorder reclaim_queue_size;
extern monitor::CountRecorder reclaim_queue_dropped;
// One sample per completed Pending sweep and class, including zero: io=unclosed (Allocations without an outcome,
// before their settle age), young (other Allocations before pending_timeout_s) or ready (due Allocations and every
// RemoveRef), as listed; and the oldest one's age in seconds.
extern monitor::DistributionRecorder pending_backlog;
extern monitor::DistributionRecorder pending_oldest_age_seconds;
// The service's scheduler, per loop (instance=pending/candidate/reclaim/compaction/stats/leak_sweep/purge, no table
// tag): how long each step took; how long each cycle over the tables took, for cycles that ran a step (how long a
// ready table can wait for its turn); and failed steps by statusCode.
extern monitor::LatencyRecorder maintenance_step_latency;
extern monitor::LatencyRecorder maintenance_cycle_latency;
extern monitor::CountRecorder maintenance_step_failures;
// One sample per finished leak sweep of a table (instance=leak_sweep): io=entries_checked, entries_retired, errors
// (chunks or chains it failed to check), duration_seconds and next_interval_seconds.
extern monitor::DistributionRecorder leak_sweep;
// One sample per discovered table and Catalog refresh: tag=<table UUID>, mount_name=<table name>.
// The value carries no meaning; it only lets dashboards map UUIDs to names.
extern monitor::CountRecorder table_info;

void recordMaintenanceResult(Uuid table, std::string_view work, const maintenance::CandidatePassResult &result);
void recordMaintenanceResult(Uuid table, std::string_view work, const maintenance::CompactionResult &result);
void recordPurgeItems(Uuid table, uint64_t blobsRemoved, uint64_t ssdRecordsRemoved);
void recordMaintenanceIssue(Uuid table, std::string_view work, const Status &status);
void recordMaintenanceProgress(Uuid table, std::string_view work);
// Call only with the totals of a sweep over the whole Candidate range.
void recordReclaimBacklog(Uuid table, std::string_view work, const maintenance::CandidatePassResult &sweep);
// Call only with the totals of a collect sweep over the whole Pending range.
void recordPendingBacklog(Uuid table, const maintenance::PendingBacklog &sweep);
void recordLeakSweep(Uuid table,
                     const LeakSweepProgress &sweep,
                     uint64_t durationSeconds,
                     uint64_t nextIntervalSeconds);
void recordTableStats(Uuid table, const TableStatsRecord &snapshot);
void recordTableInfo(Uuid table, std::string_view name);

// ============================================================================
// Helpers
// ============================================================================

inline monitor::TagSet statusCodeTag(status_code_t code) {
  return monitor::TagSet::create(monitor::TagKey::kStatusCode, StatusCode::toString(code));
}

/// Failures of one step counted by status code, recorded once per code: a batch's failures share few codes.
class StatusCodeCounts {
 public:
  void add(status_code_t code) {
    for (auto &[counted, n] : counts_) {
      if (counted == code) {
        ++n;
        return;
      }
    }
    counts_.emplace_back(code, 1);
  }

  void record(monitor::CountRecorder &recorder) const {
    for (const auto &[code, n] : counts_) recorder.addSample(n, statusCodeTag(code));
  }

 private:
  folly::small_vector<std::pair<status_code_t, uint64_t>, 2> counts_;
};

}  // namespace hf3fs::blob_kv
