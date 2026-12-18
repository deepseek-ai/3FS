#include "client/kvcache/Metrics.h"

#include "common/monitor/Recorder.h"

namespace hf3fs::kvcache {

// ============================================================================
// Layer 1: User API metrics
// ============================================================================

monitor::LatencyRecorder overall_latency{"kvcache_client.overall_latency"};
monitor::DistributionRecorder batch_size{"kvcache_client.batch_size"};
monitor::DistributionRecorder blob_data_size{"kvcache_client.blob_data_size"};

monitor::CountRecorder num_ops{"kvcache_client.num_ops", true};
monitor::CountRecorder num_blobs{"kvcache_client.num_blobs", true};
monitor::CountRecorder num_failed_blobs{"kvcache_client.num_failed_blobs", true};
monitor::CountRecorder data_bytes{"kvcache_client.data_bytes", true};

// ============================================================================
// Layer 2: Transaction metrics
// ============================================================================

monitor::LatencyRecorder txn_latency{"kvcache_client.txn_latency"};

monitor::CountRecorder num_txn_retries{"kvcache_client.num_txn_retries", true};
monitor::CountRecorder num_txn_retry_errors{"kvcache_client.num_txn_retry_errors", true};

// ============================================================================
// Layer 3: Intra-transaction path metrics
// ============================================================================

// Read path
monitor::CountRecorder num_read_cr{"kvcache_client.num_read_cr", true};
monitor::CountRecorder num_read_ec{"kvcache_client.num_read_ec", true};
monitor::CountRecorder num_read_ec_full_scan{"kvcache_client.num_read_ec_full_scan", true};
monitor::CountRecorder num_ec_reconstruct{"kvcache_client.num_ec_reconstruct", true};
monitor::CountRecorder num_ec_reconstruct_needed{"kvcache_client.num_ec_reconstruct_needed", true};
monitor::CountRecorder num_ec_decoded{"kvcache_client.num_ec_decoded", true};
monitor::CountRecorder num_ec_decoded_bytes{"kvcache_client.num_ec_decoded_bytes", true};
monitor::CountRecorder num_ec_reconstruct_bytes{"kvcache_client.num_ec_reconstruct_bytes", true};
monitor::CountRecorder num_ec_cannot_reconstruct{"kvcache_client.num_ec_cannot_reconstruct", true};
monitor::CountRecorder num_blob_not_found{"kvcache_client.num_blob_not_found", true};

// Reconstruct-on-read skips
monitor::CountRecorder num_reconstruct_skipped_deadline{"kvcache_client.num_reconstruct_skipped_deadline", true};
monitor::CountRecorder num_reconstruct_skipped_bandwidth{"kvcache_client.num_reconstruct_skipped_bandwidth", true};
monitor::CountRecorder num_reconstruct_skipped_disabled{"kvcache_client.num_reconstruct_skipped_disabled", true};
monitor::CountRecorder num_migrate_skipped_deadline{"kvcache_client.num_migrate_skipped_deadline", true};
monitor::CountRecorder num_cleanup_skipped_deadline{"kvcache_client.num_cleanup_skipped_deadline", true};

// Write path
monitor::CountRecorder num_write_cr{"kvcache_client.num_write_cr", true};
monitor::CountRecorder num_write_ec{"kvcache_client.num_write_ec", true};
monitor::CountRecorder num_overwrite{"kvcache_client.num_overwrite", true};
monitor::CountRecorder num_overwrite_skipped{"kvcache_client.num_overwrite_skipped", true};
monitor::CountRecorder num_tolerated_frag_failures{"kvcache_client.num_tolerated_frag_failures", true};
monitor::CountRecorder num_chain_unavailable{"kvcache_client.num_chain_unavailable", true};

// Remove path
monitor::CountRecorder num_remove_cr{"kvcache_client.num_remove_cr", true};
monitor::CountRecorder num_remove_ec{"kvcache_client.num_remove_ec", true};
monitor::CountRecorder num_remove_not_found{"kvcache_client.num_remove_not_found", true};
monitor::CountRecorder num_remove_stale{"kvcache_client.num_remove_stale", true};
monitor::CountRecorder num_remove_force_access_protected{"kvcache_client.num_remove_force_access_protected", true};
monitor::CountRecorder num_remove_skipped_in_progress{"kvcache_client.num_remove_skipped_in_progress", true};
monitor::LatencyRecorder remove_secondary_age{"kvcache_client.remove_secondary_age"};

// GC path
monitor::CountRecorder num_gc_started{"kvcache_client.num_gc_started", true};
monitor::CountRecorder num_gc_frag_remove_ok{"kvcache_client.num_gc_frag_remove_ok", true};
monitor::CountRecorder num_gc_frag_etag_retry{"kvcache_client.num_gc_frag_etag_retry", true};
monitor::CountRecorder num_gc_frag_remove_failed{"kvcache_client.num_gc_frag_remove_failed", true};
monitor::CountRecorder num_gc_completed{"kvcache_client.num_gc_completed", true};

// GC scan path
monitor::CountRecorder num_gc_scan_processed{"kvcache_client.num_gc_scan_processed", true};
monitor::CountRecorder num_gc_scan_skipped{"kvcache_client.num_gc_scan_skipped", true};
monitor::CountRecorder num_gc_scan_failed{"kvcache_client.num_gc_scan_failed", true};

// per-blob EC group migration path
monitor::CountRecorder num_pbmigrate_done{"kvcache_client.num_pbmigrate_done", true};
monitor::CountRecorder num_pbmigrate_skipped_active_writer{"kvcache_client.num_pbmigrate_skipped_active_writer", true};
monitor::CountRecorder num_pbmigrate_skipped_identical{"kvcache_client.num_pbmigrate_skipped_identical", true};
monitor::CountRecorder num_pbmigrate_skipped_overlap{"kvcache_client.num_pbmigrate_skipped_overlap", true};
monitor::CountRecorder num_pbmigrate_failed{"kvcache_client.num_pbmigrate_failed", true};

// DEPRECATED: migration metrics (scheme removed, kept for compatibility)
monitor::CountRecorder num_migrate_triggered{"kvcache_client.num_migrate_triggered", true};
monitor::CountRecorder num_migrate_cr{"kvcache_client.num_migrate_cr", true};
monitor::CountRecorder num_migrate_ec{"kvcache_client.num_migrate_ec", true};
monitor::CountRecorder num_migrate_skipped_exists{"kvcache_client.num_migrate_skipped_exists", true};
monitor::CountRecorder num_migrate_skipped_in_progress{"kvcache_client.num_migrate_skipped_in_progress", true};
monitor::CountRecorder num_migrate_skipped_conflict{"kvcache_client.num_migrate_skipped_conflict", true};
monitor::CountRecorder num_migrate_pool_full{"kvcache_client.num_migrate_pool_full", true};
monitor::CountRecorder num_migrate_failed{"kvcache_client.num_migrate_failed", true};
monitor::CountRecorder num_read_from_migration_source{"kvcache_client.num_read_from_migration_source", true};
monitor::CountRecorder num_active_migrate_migrated{"kvcache_client.num_active_migrate_migrated", true};
monitor::CountRecorder num_active_migrate_skipped{"kvcache_client.num_active_migrate_skipped", true};
monitor::CountRecorder num_active_migrate_filtered{"kvcache_client.num_active_migrate_filtered", true};
monitor::CountRecorder num_active_migrate_read_failed{"kvcache_client.num_active_migrate_read_failed", true};
monitor::CountRecorder num_active_migrate_write_failed{"kvcache_client.num_active_migrate_write_failed", true};

// ============================================================================
// Layer 4a: IO step metrics
// ============================================================================

monitor::LatencyRecorder io_latency{"kvcache_client.io_latency"};
monitor::DistributionRecorder io_num_ops{"kvcache_client.io_num_ops"};
monitor::CountRecorder io_failed_ops{"kvcache_client.io_failed_ops", true};

// ============================================================================
// Layer 4b: Chunk-level IO metrics
// ============================================================================

monitor::CountRecorder io_read_chunks{"kvcache_client.io_read_chunks", true};
monitor::CountRecorder io_read_bytes{"kvcache_client.io_read_bytes", true};
monitor::CountRecorder io_write_chunks{"kvcache_client.io_write_chunks", true};
monitor::CountRecorder io_write_bytes{"kvcache_client.io_write_bytes", true};
monitor::CountRecorder io_read_failed{"kvcache_client.io_read_failed", true};
monitor::CountRecorder io_write_failed{"kvcache_client.io_write_failed", true};

// ============================================================================
// Layer 5: Meta size
// ============================================================================

monitor::DistributionRecorder meta_size{"kvcache_client.meta_size"};

// ============================================================================
// IOTagCache
// ============================================================================

IOTagCache IOTagCache::create(const monitor::TagSet &opTagSet) {
  auto step = [&](std::string_view callerInfo) -> IOStepTag {
    return {callerInfo, opTagSet.newTagSet(monitor::TagKey::kTag, callerInfo)};
  };
  IOTagCache c;
  c.opTagSet = opTagSet;
  // Layer 4a: IO step tags
  c.readCR = step("readCR");
  c.readEC = step("readEC");
  c.readECFullScan = step("readECFullScan");
  c.cleanupBlob = step("cleanupBlob");
  c.writeCR = step("writeCR");
  c.writeEC_start = step("writeEC.start");
  c.writeEC_commit = step("writeEC.commit");
  c.writeEC_frags = step("writeEC.frags");
  c.writeEC_fragsRetry = step("writeEC.fragsRetry");
  c.removeCond_CR = step("removeCond.CR");
  c.removeCond_EC = step("removeCond.EC");
  c.removeForce_startGC = step("removeForce.startGC");
  c.removeForce_CR = step("removeForce.CR");
  c.removeForce_EC = step("removeForce.EC");
  c.gc_removeFrags = step("gc.removeFrags");
  c.gc_ownershipCheck = step("gc.ownershipCheck");
  c.gc_removeFragsRetry = step("gc.removeFragsRetry");
  c.gc_removeGC = step("gc.removeGC");
  c.scanGC_markStarted = step("scanGC.markStarted");
  c.reconstruct_readMeta = step("reconstruct.readMeta");
  c.reconstruct_writeFrags = step("reconstruct.writeFrags");
  c.migrate_start = step("migrate.start");
  c.migrate_commit = step("migrate.commit");
  c.inspectEC = step("inspectEC");
  c.injectGcChunk_delMeta = step("injectGcChunk.delMeta");
  c.injectGcChunk = step("injectGcChunk");
  // Layer 4b: chunk type tags
  c.chunkTags[static_cast<size_t>(KvChunkMetricType::kData)] = opTagSet.newTagSet(monitor::TagKey::kTag, "data");
  c.chunkTags[static_cast<size_t>(KvChunkMetricType::kMeta)] = opTagSet.newTagSet(monitor::TagKey::kTag, "meta");
  c.chunkTags[static_cast<size_t>(KvChunkMetricType::kGc)] = opTagSet.newTagSet(monitor::TagKey::kTag, "gc");
  c.chunkTags[static_cast<size_t>(KvChunkMetricType::kEcFrag)] = opTagSet.newTagSet(monitor::TagKey::kTag, "ecFrag");
  c.chunkTags[static_cast<size_t>(KvChunkMetricType::kOther)] = opTagSet.newTagSet(monitor::TagKey::kTag, "other");
  return c;
}

void ChunkIOAccumulator::flush(const IOTagCache &cache) {
  for (int i = 0; i < kNumTypes; i++) {
    if (read[i].chunks > 0) {
      io_read_chunks.addSample(read[i].chunks, cache.chunkTags[i]);
      io_read_bytes.addSample(read[i].bytes, cache.chunkTags[i]);
    }
    if (write[i].chunks > 0) {
      io_write_chunks.addSample(write[i].chunks, cache.chunkTags[i]);
      if (write[i].bytes > 0) {
        io_write_bytes.addSample(write[i].bytes, cache.chunkTags[i]);
      }
    }
  }
  reset();
}

}  // namespace hf3fs::kvcache
