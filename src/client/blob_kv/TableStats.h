#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "client/blob_kv/TableFeatures.h"
#include "client/blob_kv/TableScan.h"
#include "common/serde/Serde.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"

namespace hf3fs::blob_kv {

// Observations over a scan interval, not a snapshot or deletion authorization.
struct TableStats {
  SERDE_STRUCT_FIELD(metaBytes, uint64_t{});
  SERDE_STRUCT_FIELD(liveKeys, uint64_t{});
  SERDE_STRUCT_FIELD(tombstones, uint64_t{});
  SERDE_STRUCT_FIELD(logicalBytes, uint64_t{});
  SERDE_STRUCT_FIELD(pendingRecords, uint64_t{});
  SERDE_STRUCT_FIELD(pendingBytes, uint64_t{});
  SERDE_STRUCT_FIELD(hddBlobs, uint64_t{});
  // Sum of committed Blob lengths from listing; excludes replication/EC/engine overhead.
  SERDE_STRUCT_FIELD(hddCapacityBytes, uint64_t{});
  SERDE_STRUCT_FIELD(candidateRecords, uint64_t{});
  SERDE_STRUCT_FIELD(candidateBytes, uint64_t{});  // Encoded SSD values, not engine/replica space.
  // Live keys whose value is empty, a subset of liveKeys. Only scans count them: empty values have no Allocation and
  // no RemoveRef, so the journal never sees them.
  SERDE_STRUCT_FIELD(emptyValues, uint64_t{});
  // Live keys whose value is stored inline in the SSD MetaChunk (inlineSize > 0); a subset of liveKeys.
  SERDE_STRUCT_FIELD(inlineKeys, uint64_t{});
  // Logical bytes of those inline values; a subset of logicalBytes. metaBytes counts them with the KeyRecord headers.
  SERDE_STRUCT_FIELD(inlineBytes, uint64_t{});
};

/// Changes maintenance consumed since the last merge: closed Allocations add their published keys and chunks,
/// RemoveRefs subtract the keys and bytes they retire, reclamation subtracts the Blobs it removes.
struct TableStatsDelta {
  int64_t liveKeys = 0;
  int64_t logicalBytes = 0;
  int64_t hddBlobs = 0;
  int64_t hddCapacityBytes = 0;

  bool empty() const { return !liveKeys && !logicalBytes && !hddBlobs && !hddCapacityBytes; }
  TableStatsDelta &operator+=(const TableStatsDelta &other) {
    liveKeys += other.liveKeys;
    logicalBytes += other.logicalBytes;
    hddBlobs += other.hddBlobs;
    hddCapacityBytes += other.hddCapacityBytes;
    return *this;
  }
};

/// Present when the journal keeps liveKeys, logicalBytes, hddBlobs and hddCapacityBytes between scans. The other
/// counts change only with scans, which replace all counts and keep the journal.
struct TableStatsJournal {
  SERDE_STRUCT_FIELD(startedAtUs, int64_t{});     // Counts follow the journal from here, e.g. the table's creation.
  SERDE_STRUCT_FIELD(lastMergedAtUs, int64_t{});  // Freshness of the journaled counts.
};

struct TableStatsRecord {
  // Also orders LWW updates; retained for future scan scheduling optimizations.
  SERDE_STRUCT_FIELD(startedAtUs, int64_t{});
  SERDE_STRUCT_FIELD(completedAtUs, int64_t{});
  SERDE_STRUCT_FIELD(stats, TableStats{});
  SERDE_STRUCT_FIELD(journal, std::optional<TableStatsJournal>{});
  // SSD key chain stride of the scan that produced `stats` (1 = all key chains, N > 1 = 1-in-N key chains scaled up;
  // 0 = unscanned creation record or legacy record written before this field existed). HDD chains are always full.
  SERDE_STRUCT_FIELD(sampleEvery, uint32_t{0});
};

// The record TableCatalog::create writes, before any scan has completed.
inline bool isCreationRecord(const TableStatsRecord &record, uint64_t createdAtUs) {
  return record.startedAtUs == record.completedAtUs && record.completedAtUs == static_cast<int64_t>(createdAtUs);
}

struct TableStatsScan {
  enum class Kind { kMeta, kPending, kHdd, kCandidate };
  struct Range {
    flat::ChainId chain;
    Kind kind;
    ChainScanCursor cursor;
    TableStats stats;
  };
  Uuid table{};
  // Sampling for large tables. 1 (default) scans every chain. N > 1 scans only one SSD key chain in N (chains 0, N, 2N,
  // ...) and multiplies the SSD counts by (all key chains / key chains scanned); keys are spread evenly over key chains
  // by hash. HDD chains are always scanned in full, so Blob counts are exact. Set it before the first call of a scan;
  // later calls keep it.
  uint32_t sampleEvery = 1;
  size_t keyChains = 0;  // Number of SSD key chains when the scan started, used to scale up a sample.
  int64_t startedAtUs = 0;
  int64_t completedAtUs = 0;
  std::vector<Range> ranges{};

  bool complete() const {
    return !ranges.empty() &&
           std::all_of(ranges.begin(), ranges.end(), [](const auto &range) { return range.cursor.done; });
  }
};

}  // namespace hf3fs::blob_kv
