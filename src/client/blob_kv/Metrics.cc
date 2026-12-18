#include "client/blob_kv/Metrics.h"

#include "client/blob_kv/Compaction.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/TableStats.h"

namespace hf3fs::blob_kv {

// ============================================================================
// Layer 1: User API metrics
// ============================================================================

monitor::LatencyRecorder overall_latency{"blobkv.overall_latency"};
monitor::DistributionRecorder batch_size{"blobkv.batch_size"};
monitor::DistributionRecorder blob_data_size{"blobkv.blob_data_size"};

monitor::CountRecorder num_ops{"blobkv.num_ops", true};
monitor::CountRecorder num_blobs{"blobkv.num_blobs", true};
monitor::CountRecorder num_failed_blobs{"blobkv.num_failed_blobs", true};
monitor::CountRecorder data_bytes{"blobkv.data_bytes", true};

// ============================================================================
// Layer 2: Per-step latency
// ============================================================================

monitor::LatencyRecorder step_latency{"blobkv.step_latency"};

// ============================================================================
// Layer 3: Pack & space metrics
// ============================================================================

monitor::DistributionRecorder chunk_data_bytes{"blobkv.chunk_data_bytes"};
monitor::DistributionRecorder chunk_num_blobs{"blobkv.chunk_num_blobs"};
monitor::DistributionRecorder num_chunks_per_batch{"blobkv.num_chunks_per_batch"};

monitor::DistributionRecorder footer_used_bytes{"blobkv.footer_used_bytes"};

// ============================================================================
// Layer 4: Failure & conflict counters
// ============================================================================

monitor::CountRecorder pending_write_failed{"blobkv.pending_write_failed", true};
monitor::CountRecorder hdd_write_failed{"blobkv.hdd_write_failed", true};
monitor::CountRecorder publication_failed{"blobkv.publication_failed", true};
monitor::CountRecorder allocation_unclosed{"blobkv.allocation_unclosed", true};
monitor::CountRecorder placement_decisions{"blobkv.placement.decisions", true};
monitor::CountRecorder placement_samples{"blobkv.placement.samples", true};
monitor::CountRecorder placement_sample_failed_nodes{"blobkv.placement.sample_failed_nodes", true};
monitor::CountRecorder placement_sample_unmeasured_chains{"blobkv.placement.sample_unmeasured_chains", true};

const monitor::TagSet &placementOutcomeTag(PlacementOutcome outcome) {
  static const std::array<monitor::TagSet, 3> kPlacementOutcomeTags = {
      monitor::instanceTagSet("balanced"),
      monitor::instanceTagSet("all_above_emergency"),
      monitor::instanceTagSet("no_sample"),
  };
  const auto index = static_cast<size_t>(outcome);
  if (index < kPlacementOutcomeTags.size()) {
    return kPlacementOutcomeTags[index];
  }
  static const monitor::TagSet kUnknownTag = monitor::instanceTagSet("unknown");
  return kUnknownTag;
}

void recordPlacementDecisions(PlacementOutcome outcome, int64_t count) {
  if (count <= 0) {
    return;
  }
  // Cache only TagSet, never TagRef: Monitor::collectAndClean evicts idle child recorders after 5-10 min.
  placement_decisions.addSample(count, placementOutcomeTag(outcome));
}
monitor::CountRecorder remove_ref_written{"blobkv.remove_ref.written", true};
monitor::CountRecorder remove_ref_dropped{"blobkv.remove_ref.dropped", true};
monitor::CountRecorder remove_ref_failed{"blobkv.remove_ref.failed", true};
monitor::DistributionRecorder keystore_value_bytes{"blobkv.keystore_value_bytes"};
monitor::CountRecorder keystore_value_non_inline{"blobkv.keystore_value_non_inline", true};
monitor::CountRecorder keystore_replayed_commit{"blobkv.keystore_replayed_commit", true};
monitor::CountRecorder ssd_read_failed{"blobkv.ssd_read_failed", true};
monitor::CountRecorder hdd_read_failed{"blobkv.hdd_read_failed", true};
monitor::CountRecorder num_not_found{"blobkv.num_not_found", true};
monitor::CountRecorder get_reread{"blobkv.get_reread", true};
monitor::CountRecorder num_deleted{"blobkv.num_deleted", true};
monitor::CountRecorder num_delete_not_found{"blobkv.num_delete_not_found", true};

// ============================================================================
// Layer 5: Batch buffer allocation metrics
// ============================================================================

monitor::DistributionRecorder batch_buf_rounds{"blobkv.batch_buf_rounds"};
monitor::CountRecorder batch_buf_exhausted{"blobkv.batch_buf_exhausted", true};

// ============================================================================
// Layer 6: Maintenance metrics
// ============================================================================

monitor::CountRecorder maintenance_items{"blobkv.maintenance.items", true};
monitor::CountRecorder maintenance_issues{"blobkv.maintenance.issues", true};
monitor::ValueRecorder maintenance_last_progress_seconds{"blobkv.maintenance.last_progress_seconds",
                                                         std::nullopt,
                                                         false};
monitor::DistributionRecorder table_stats{"blobkv.table_stats"};
monitor::DistributionRecorder reclaim_backlog{"blobkv.maintenance.reclaim_backlog"};
monitor::DistributionRecorder reclaim_oldest_age_seconds{"blobkv.maintenance.reclaim_oldest_age_seconds"};
monitor::DistributionRecorder reclaim_queue_size{"blobkv.maintenance.reclaim_queue_size"};
monitor::CountRecorder reclaim_queue_dropped{"blobkv.maintenance.reclaim_queue_dropped", true};
monitor::DistributionRecorder pending_backlog{"blobkv.maintenance.pending_backlog"};
monitor::DistributionRecorder pending_oldest_age_seconds{"blobkv.maintenance.pending_oldest_age_seconds"};
monitor::LatencyRecorder maintenance_step_latency{"blobkv.maintenance.step_latency"};
monitor::LatencyRecorder maintenance_cycle_latency{"blobkv.maintenance.cycle_latency"};
monitor::CountRecorder maintenance_step_failures{"blobkv.maintenance.step_failures", true};
monitor::DistributionRecorder leak_sweep{"blobkv.maintenance.leak_sweep"};
monitor::CountRecorder table_info{"blobkv.table_info", true};

monitor::TagSet tableMetricTag(Uuid table, std::string_view instance) {
  return {{monitor::TagKey::kTag, table.toHexString()}, {monitor::TagKey::kInstance, std::string(instance)}};
}

void recordMaintenanceProgress(Uuid table, std::string_view work) {
  maintenance_last_progress_seconds.set(UtcTime::now().toMicroseconds() / 1'000'000, tableMetricTag(table, work));
}

void recordReclaimBacklog(Uuid table, std::string_view work, const maintenance::CandidatePassResult &sweep) {
  const auto tags = tableMetricTag(table, work);
  reclaim_backlog.addSample(sweep.reclaimBacklog, tags);
  reclaim_oldest_age_seconds.addSample(sweep.reclaimOldestAgeUs / 1'000'000, tags);
}

void recordPendingBacklog(Uuid table, const maintenance::PendingBacklog &sweep) {
  const auto tags = tableMetricTag(table, "pending");
  const std::pair<std::string_view, const maintenance::PendingBacklog::CountAndOldest &> kinds[] = {
      {"unclosed", sweep.unclosed},
      {"young", sweep.young},
      {"ready", sweep.ready},
  };
  for (const auto &[name, counted] : kinds) {
    const auto kindTags = tags.newTagSet(monitor::TagKey::kIo, name);
    pending_backlog.addSample(counted.records, kindTags);
    pending_oldest_age_seconds.addSample(counted.oldestAgeUs / 1'000'000, kindTags);
  }
}

void recordLeakSweep(Uuid table,
                     const LeakSweepProgress &sweep,
                     uint64_t durationSeconds,
                     uint64_t nextIntervalSeconds) {
  const auto tags = tableMetricTag(table, "leak_sweep");
  const std::pair<std::string_view, uint64_t> fields[] = {
      {"entries_checked", sweep.entries},
      {"entries_retired", sweep.retired},
      {"errors", sweep.errors},
      {"duration_seconds", durationSeconds},
      {"next_interval_seconds", nextIntervalSeconds},
  };
  for (const auto &[name, value] : fields) leak_sweep.addSample(value, tags.newTagSet(monitor::TagKey::kIo, name));
}

void recordMaintenanceIssue(Uuid table, std::string_view work, const Status &status) {
  if (status.isOK() || status.code() == StatusCode::kInterrupted) return;
  auto tags = tableMetricTag(table, work);
  tags.addTag(monitor::TagKey::kIo, KeyStore::isWriteConflict(status) ? "conflict" : "error");
  tags.addTag(monitor::TagKey::kStatusCode, StatusCode::toString(status.code()));
  maintenance_issues.addSample(1, tags);
}

namespace {

void recordItems(Uuid table,
                 std::string_view work,
                 std::initializer_list<std::pair<std::string_view, uint64_t>> items) {
  const auto tags = tableMetricTag(table, work);
  for (const auto &[item, count] : items) {
    if (count) maintenance_items.addSample(count, tags.newTagSet(monitor::TagKey::kIo, item));
  }
}

}  // namespace

void recordPurgeItems(Uuid table, uint64_t blobsRemoved, uint64_t ssdRecordsRemoved) {
  recordItems(table, kPurgeWork, {{"blobs_removed", blobsRemoved}, {"ssd_records_removed", ssdRecordsRemoved}});
}

void recordMaintenanceResult(Uuid table, std::string_view work, const maintenance::CandidatePassResult &result) {
  recordItems(table,
              work,
              {{"scanned", result.scanned},
               {"candidates_updated", result.updated},
               {"pending_finished", result.pendingFinished},
               {"blobs_removed", result.blobsRemoved},
               {"candidates_removed", result.candidatesRemoved},
               {"missing", result.missing},
               {"deferred", result.deferred},
               {"skipped", result.skipped}});
}

void recordMaintenanceResult(Uuid table, std::string_view work, const maintenance::CompactionResult &result) {
  recordItems(table,
              work,
              {{"scanned", result.scanned},
               {"sources_selected", result.selected},
               {"keys_moved", result.keysMoved},
               {"bytes_moved", result.bytesMoved},
               {"chunks_written", result.chunksWritten},
               {"blobs_removed", result.blobsRemoved},
               {"candidates_removed", result.candidatesRemoved},
               {"candidates_updated", result.candidatesUpdated},
               {"entries_retired", result.entriesRetired},
               {"moved_retired", result.movedRetired},
               {"moved_fallback", result.movedFallback},
               {"entries_checked", result.entriesChecked},
               {"publication_conflicts", result.conflicts},
               {"skipped", result.skipped}});
}

void recordTableStats(Uuid table, const TableStatsRecord &snapshot) {
  const auto &stats = snapshot.stats;
  // DistributionRecorder emits zero-valued observations; ValueRecorder and SimpleDistributionRecorder omit them.
  const std::pair<std::string_view, uint64_t> fields[] = {
      {"live_keys", stats.liveKeys},
      {"logical_bytes", stats.logicalBytes},
      {"hdd_blobs", stats.hddBlobs},
      {"hdd_capacity_bytes", stats.hddCapacityBytes},
      {"pending_records", stats.pendingRecords},
      {"pending_bytes", stats.pendingBytes},
      {"candidate_records", stats.candidateRecords},
      {"candidate_bytes", stats.candidateBytes},
      {"empty_values", stats.emptyValues},
      {"inline_keys", stats.inlineKeys},
      {"inline_bytes", stats.inlineBytes},
      {"scan_started_seconds", static_cast<uint64_t>(snapshot.startedAtUs / 1'000'000)},
      {"scan_completed_seconds", static_cast<uint64_t>(snapshot.completedAtUs / 1'000'000)},
      {"scan_sample_every", snapshot.sampleEvery},
  };
  for (const auto &[field, value] : fields) table_stats.addSample(value, tableMetricTag(table, field));
  if (snapshot.journal) {
    table_stats.addSample(static_cast<uint64_t>(snapshot.journal->lastMergedAtUs / 1'000'000),
                          tableMetricTag(table, "journal_merged_seconds"));
  }
}

void recordTableInfo(Uuid table, std::string_view name) {
  table_info.addSample(
      1,
      {{monitor::TagKey::kTag, table.toHexString()}, {monitor::TagKey::kMountName, std::string(name)}});
}

// ============================================================================
// BlobKvTagCache
// ============================================================================

BlobKvTagCache BlobKvTagCache::create() {
  BlobKvTagCache c;
  for (size_t i = 0; i < static_cast<size_t>(BlobKvStepType::kCount); i++) {
    c.step[i] = monitor::TagSet::create(monitor::TagKey::kTag, kStepNames[i]);
  }
  return c;
}

const BlobKvTagCache &tagCache() {
  static BlobKvTagCache instance = BlobKvTagCache::create();
  return instance;
}

}  // namespace hf3fs::blob_kv
