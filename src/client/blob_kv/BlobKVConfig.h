#pragma once

#include <algorithm>
#include <optional>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChunkFooter.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Size.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::blob_kv {

// ============================================================================
// TableConfig: routing and persistent layout. ClientConfig: runtime resources.
//
// Config items are prefixed with key_ / chunk_ to indicate which store they
// belong to.  key_ targets the SSD cluster (metadata + pending), chunk_
// targets the HDD cluster (packed data blobs).
// ============================================================================

// Default and minimum key_max_meta_chunk_size: the engine's smallest non-inline allocation.
inline constexpr uint32_t kMinKeyMaxMetaChunkSize = 64 * 1024;

class TableConfig : public ConfigBase<TableConfig> {
 public:
  // ─── KeyStore (SSD: metadata + pending) ───
  CONFIG_ITEM(key_chain_table_id, flat::ChainTableId(0));
  CONFIG_ITEM(key_chain_table_version, flat::ChainTableVersion(0));
  CONFIG_ITEM(key_chain_mapper, std::string("hash_v1"));
  // Max size (bytes) for a single KeyStore value (KeyRecord, Pending, Candidate). This limits both:
  //  - Write: serialized data exceeding this is rejected at client side.
  //  - Read: used as the read length passed to storage (must be >= actual stored size).
  // Deployment-wide and raise-only: every reader (SDK clients and maintenance) must use a
  // new value before any writer does; a smaller value would truncate existing records.
  // Values <= 4 KiB (chunk_engine CHUNK_SIZE_INLINE) are inline; larger values use
  // non-inline chunks, and overwrites may cross that threshold in either direction.
  CONFIG_ITEM(key_max_meta_chunk_size, uint32_t(kMinKeyMaxMetaChunkSize));

  // ─── ChunkStore (HDD: packed data chunks) ───
  // DEPLOYMENT-IMMUTABLE once any data is written. Chain-table versions may
  // advance for expansion; each KeyRecord and PendingRecord persists the exact
  // table ID and historical version used by its write. Maintenance routes from
  // those persisted fields and treats a mismatch with this expected ID as a
  // configuration error.
  CONFIG_ITEM(chunk_chain_table_id, flat::ChainTableId(0));
  CONFIG_ITEM(chunk_chain_table_version, flat::ChainTableVersion(0));
  // DEPLOYMENT-IMMUTABLE once any data is written: KeyRecord locations depend
  // on this mapping for foreground reads.
  CONFIG_ITEM(chunk_chain_mapper, std::string("hash_v1"));

  // ─── Storage Layout ───
  // DEPLOYMENT-IMMUTABLE maximum and packing target: Location bounds and multipart
  // splitting depend on it. Adaptive foreground writes may seal smaller Blobs.
  CONFIG_ITEM(chunk_size, 16_MB);
  // Budget for the TailRecord footer at each Blob's actual tail. Small sealed
  // Blobs need only their actual Footer size, not this entire reservation.
  // Must be at least ChunkFooter::TRAILER_SIZE.
  // Two guarantees derive from this budget:
  //  - planPack seals a chunk when footer wire size would exceed it, so
  //    dataBytes <= chunk_size - footer_reserved (data capacity is stable);
  //  - readers fetching the last min(actualLength, footer_reserved) bytes get a
  //    complete TailRecord (read-amplification upper bound after length discovery).
  // Raising it is safe (old chunks are self-describing). Lowering it below a
  // previously written footer size makes maintenance retain tasks of either source.
  // Retrying with a larger read is not implemented yet.
  CONFIG_ITEM(footer_reserved, 128_KB);
  CONFIG_ITEM(max_value_size, 256_MB);
  // Maximum total MetaChunk size (KeyRecord + inline payload) stored inline in KeyStore; 0 disables inlining.
  CONFIG_ITEM(max_inline_meta_chunk_size, uint32_t{0});
  // Maximum user key length in bytes for this table (default kMaxKeyLen = 128, up to kMaxConfigurableKeyLen = 1024).
  // Per-table setting from TableRecord; cluster.toml [blob_kv] must keep the default 128.
  CONFIG_ITEM(max_key_len, uint32_t(kMaxKeyLen));
  // Tags size is NOT a separate config knob: per-key tags are bounded by two
  // physical limits checked in planPack — the KeyRecord serde estimate against
  // key_max_meta_chunk_size and the footer entry wire size against footer_reserved.

 public:
  uint64_t chunkDataCapacity() const { return chunk_size() - footer_reserved(); }

  Result<Void> overallValidate() const override {
    RETURN_ON_ERROR_WRAP(ChunkFooter::validateBudget(chunk_size(), footer_reserved()),
                         StatusCode::kConfigValidateFailed,
                         "Invalid chunk layout");
    // Existing records may use the whole default budget; the value can only be raised.
    if (key_max_meta_chunk_size() < kMinKeyMaxMetaChunkSize) {
      return makeError(StatusCode::kConfigValidateFailed,
                       fmt::format("key_max_meta_chunk_size ({}) must be >= {}",
                                   key_max_meta_chunk_size(),
                                   kMinKeyMaxMetaChunkSize));
    }
    if (max_inline_meta_chunk_size() != 0 &&
        (max_inline_meta_chunk_size() <= keyRecordMaxSerdeSize({}, /*numLocations=*/0) ||
         max_inline_meta_chunk_size() > key_max_meta_chunk_size())) {
      return makeError(StatusCode::kConfigValidateFailed,
                       fmt::format("max_inline_meta_chunk_size ({}) must be 0 or in ({}, {}]",
                                   max_inline_meta_chunk_size(),
                                   keyRecordMaxSerdeSize({}, /*numLocations=*/0),
                                   key_max_meta_chunk_size()));
    }
    if (max_key_len() < kMaxKeyLen || max_key_len() > kMaxConfigurableKeyLen) {
      return makeError(
          StatusCode::kConfigValidateFailed,
          fmt::format("max_key_len ({}) must be in [{}, {}]", max_key_len(), kMaxKeyLen, kMaxConfigurableKeyLen));
    }
    // A smaller limit makes the multipart path unreachable and rejects existing
    // larger values on reads. Lower chunk_size to test multipart with small values.
    if (max_value_size() < chunkDataCapacity()) {
      return makeError(
          StatusCode::kConfigValidateFailed,
          fmt::format("max_value_size ({}) must be >= chunkDataCapacity ({})", max_value_size(), chunkDataCapacity()));
    }
    return Void{};
  }

  ChunkStoreRoute chunkStoreRoute() const {
    return ChunkStoreRoute{
        .chainTableId = chunk_chain_table_id(),
        .chainTableVersion = chunk_chain_table_version(),
        .chainMapper = chunk_chain_mapper(),
        .subtype = storage::DataChunkSubtype::BlobKv,
    };
  }
};

/// Upper bound of allocation_entry_lengths_max_entries, which bounds the closed Allocation's size.
inline constexpr uint32_t kMaxAllocationEntryLengths = 64;

inline constexpr uint32_t kDefaultPlacementCandidateCount = 4;
/// Upper bound of candidate_count so per-chunk candidate buffers stay fixed-size on the stack.
inline constexpr uint32_t kMaxPlacementCandidateCount = 16;

enum class PlacementStrategy : uint8_t {
  Random,
  Headroom,
};

// Where new chunks go. With Headroom (default), each new chunk draws `candidate_count` random UUIDs and chooses one
// with probability proportional to clamped headroom above `max(chain_usage, low_threshold)` up to
// `emergency_threshold`, where `chain_usage` is the fullest sampled disk among its CR replicas and EC group
// (ChunkPlacement.h). Chains at or below `low_threshold` share equal weight (uniform random); setting
// `low_threshold == emergency_threshold` picks uniformly below that watermark and least-loaded at or above it.
// Reads find a chunk from its UUID alone, so switching strategies changes nothing already written.
class PlacementConfig : public ConfigBase<PlacementConfig> {
 public:
  CONFIG_HOT_UPDATED_ITEM(strategy, PlacementStrategy::Headroom);
  // Number of candidate UUIDs evaluated per new chunk in [2, kMaxPlacementCandidateCount].
  CONFIG_HOT_UPDATED_ITEM(candidate_count, uint32_t(kDefaultPlacementCandidateCount), [](uint32_t count) {
    return count >= 2 && count <= kMaxPlacementCandidateCount;
  });
  // Chains at or below this usage share equal peak weight (uniform random among them) so low-usage disks spread IO
  // evenly before capacity balancing kicks in. 0.0 weights across the full [0, emergency_threshold) range; setting
  // low_threshold >= emergency_threshold picks uniformly below emergency_threshold and least-loaded at or above it.
  CONFIG_HOT_UPDATED_ITEM(low_threshold, 0.85, [](double usage) { return usage >= 0.0 && usage <= 1.0; });
  // Chains at or above this usage have zero weight and are avoided while any sampled chain is below it.
  CONFIG_HOT_UPDATED_ITEM(emergency_threshold, 0.90, [](double usage) { return usage > 0.0 && usage <= 1.0; });
  // Minimum fraction of CR chains with at least one sampled replica required before publishing a refreshed snapshot.
  CONFIG_HOT_UPDATED_ITEM(min_chain_coverage, 0.80, [](double ratio) { return ratio > 0.0 && ratio <= 1.0; });
  // How often a writing process refreshes disk usage from storage nodes (plus internal jitter).
  CONFIG_HOT_UPDATED_ITEM(refresh_interval, 5_min, [](Duration interval) { return interval >= 1_s; });
  // Time window over which each refresh spreads its shuffled per-node querySpaceInfo RPCs; 0s sends all at once.
  CONFIG_HOT_UPDATED_ITEM(sample_spread, 10_s, [](Duration spread) { return spread >= Duration::zero(); });
};

class ClientConfig : public ConfigBase<ClientConfig> {
 public:
  CONFIG_ITEM(verify_read_crc, true);
  CONFIG_OBJ(placement, PlacementConfig);

  // ─── Timeouts & Retry ───
  CONFIG_HOT_UPDATED_ITEM(default_timeout_us, uint64_t((30_s).asUs().count()));
  // Reclaim waits ten minutes after a zero-reference check. Readers must finish within five.
  CONFIG_HOT_UPDATED_ITEM(max_timeout_us, uint64_t((5_min).asUs().count()), [](uint64_t us) {
    return us > 0 && us <= uint64_t((5_min).asUs().count());
  });

  // ─── Packing Parameters ───
  // Upgrade maintenance readers before deploying writers with this default.
  // Packing still targets chunk_size; sealed foreground chunks use 64KiB power-of-two classes.
  CONFIG_HOT_UPDATED_ITEM(adaptive_chunk_size, true);
  CONFIG_HOT_UPDATED_ITEM(max_batch_put_count, uint32_t(10000));
  CONFIG_HOT_UPDATED_ITEM(max_batch_get_count, uint32_t(10000));
  // Meta-only gets read KeyRecords from SSD only and hold no value buffers, so they take far more keys per call.
  CONFIG_HOT_UPDATED_ITEM(max_batch_get_meta_count, uint32_t(65536));
  // Bound aggregate logical bytes independently of the RDMA pool. Read output
  // buffers survive across RDMA rounds until batchGet returns, so Rounds alone
  // cannot cap them. Put uses the same bound to cap CPU work per API call.
  CONFIG_HOT_UPDATED_ITEM(max_batch_put_bytes, uint64_t(2_GB));
  CONFIG_HOT_UPDATED_ITEM(max_batch_get_bytes, uint64_t(2_GB));
  // Closed Allocations carry each entry's length when the group has at most this many entries, so maintenance can
  // register the chunk without reading its Footer; 0 disables.
  CONFIG_HOT_UPDATED_ITEM(allocation_entry_lengths_max_entries, uint32_t(16));

  // ─── Buffer Pool (shared read/write) ───
  // Total RDMA memory budget for chunk buffers. Count = chunk_buf_total / chunk_size.
  // Shared by both read and write paths (tryAlloc is non-blocking, no deadlock).
  CONFIG_ITEM(chunk_buf_total, 2_GB);

  // Maintenance age limits; these do not start or schedule any background work.
  // Pending age threshold (not writer fencing).
  CONFIG_HOT_UPDATED_ITEM(pending_timeout_s, uint32_t((10_min).asSec().count()));
  // Per-Candidate recheck delay in check-only mode; reclaim always checks current references.
  CONFIG_HOT_UPDATED_ITEM(gc_scan_interval_s, uint32_t((30_min).asSec().count()));

  // Legacy no-ops: accepted for existing service files. Scheduling lives in [maintenance];
  // the reclamation reader grace is kCandidateReclaimGrace, not gc_grace_period_s.
  CONFIG_HOT_UPDATED_ITEM(pending_scan_interval_s, uint32_t((2_min).asSec().count()));
  CONFIG_HOT_UPDATED_ITEM(gc_grace_period_s, uint32_t((5_min).asSec().count()));
  // No effect: maintenance registers small chunks when it consumes closed Allocations.
  CONFIG_HOT_UPDATED_ITEM(small_chunk_threshold_percent, uint32_t(50));

 public:
  // API timeouts use the configured default for 0/nullopt and always apply the cap.
  uint64_t resolveTimeout(std::optional<uint64_t> timeoutUs) const {
    const auto requested = timeoutUs.value_or(0);
    return std::min(requested ? requested : default_timeout_us(), max_timeout_us());
  }

  Result<Void> overallValidate() const override {
    if (allocation_entry_lengths_max_entries() > kMaxAllocationEntryLengths) {
      return makeError(
          StatusCode::kConfigValidateFailed,
          fmt::format("allocation_entry_lengths_max_entries must be at most {}", kMaxAllocationEntryLengths));
    }
    if (max_batch_put_count() == 0 || max_batch_get_count() == 0 || max_batch_get_meta_count() == 0) {
      return makeError(StatusCode::kConfigValidateFailed, "batch counts must be non-zero");
    }
    if (default_timeout_us() == 0 || max_timeout_us() == 0 || default_timeout_us() > max_timeout_us()) {
      return makeError(StatusCode::kConfigValidateFailed, "default_timeout_us must be in (0, max_timeout_us]");
    }
    const uint64_t pendingTimeoutUs = (1_s * pending_timeout_s()).asUs().count();
    if (pendingTimeoutUs < max_timeout_us() + uint64_t((1_min).asUs().count())) {
      return makeError(StatusCode::kConfigValidateFailed,
                       "pending_timeout_s must cover max_timeout_us plus 60s clock skew margin");
    }
    return Void{};
  }
};

inline Result<Void> validateConfig(const TableConfig &table, const ClientConfig &client) {
  RETURN_ON_ERROR(table.validate());
  RETURN_ON_ERROR(client.validate());
  if (client.chunk_buf_total() < table.chunk_size()) {
    return makeError(StatusCode::kConfigValidateFailed,
                     fmt::format("chunk_buf_total ({}) must hold at least one chunk ({})",
                                 client.chunk_buf_total(),
                                 table.chunk_size()));
  }
  if (client.max_batch_put_bytes() < table.max_value_size() || client.max_batch_get_bytes() < table.max_value_size()) {
    return makeError(StatusCode::kConfigValidateFailed, "batch byte limits must cover max_value_size");
  }
  return Void{};
}

}  // namespace hf3fs::blob_kv
