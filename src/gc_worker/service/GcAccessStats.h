#pragma once

#include "GcWorkerTypes.h"

namespace hf3fs::gc_worker::server {

/// Phase 3: fill access time/count statistics from the merged blob metadata.
/// tableAccum contains the counts, sizes and hotspot metadata staged in Phase 1;
/// BlobEntry::hotspotIndex associates a blob with its physical table's hotspot.
/// Each hotspot's blobCount must match its staged membership so its digest
/// buffers can be released as soon as all samples have been collected.
/// Distributions cover all scanned blobs, before any eviction, including scans
/// with eviction disabled.
/// ACCESS counts use the merged count of every scanned blob, so never-accessed
/// blobs contribute zero to both the per-table distribution and the exact
/// zero-share ratios (per table and per hotspot).
/// STATE reuse age uses only the merged primary timestamp; the general reuse
/// age distribution uses the effective primary/secondary access time.
void computeAccessStats(const BlobEntries &allBlobs,
                        UtcTime now,
                        Duration secondaryValidDuration,
                        robin_hood::unordered_map<std::string, gc_worker::GcTableStats> &tableAccum);

}  // namespace hf3fs::gc_worker::server
