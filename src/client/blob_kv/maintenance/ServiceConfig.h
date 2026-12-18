#pragma once

#include <algorithm>

#include "client/blob_kv/TableScan.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Size.h"

namespace hf3fs::blob_kv::maintenance {

// Pending collection, which is also how the service notices activity: without it nothing is watched, no table is
// skipped as idle and every table counts as changed for Stats.
struct PendingLoopConfig : ConfigBase<PendingLoopConfig> {
  CONFIG_HOT_UPDATED_ITEM(interval, 10_s, [](Duration t) { return t >= 0_s; });
  // A table whose last round listed nothing waits max(interval, idle_interval) for the next.
  CONFIG_HOT_UPDATED_ITEM(idle_interval, 1_min, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(concurrency, 64u, ConfigCheckers::checkPositive);
  // An unclosed Allocation waits this long, then entries of its chunks no KeyRecord references are retired. Without
  // a storage fence, the age is what keeps a late write from landing after the check.
  CONFIG_HOT_UPDATED_ITEM(settle_unclosed_after, 30_min, [](Duration t) { return t >= 0_s; });
};

// Candidate checks and due reclamation share concurrency (candidateCheckConcurrency, candidateReclaimConcurrency).
// Zero interval: no Candidate/Reclaim loops, and Compaction reclaims (reclaimInCompaction).
// Full-table Reclaim sweeps run at reclaim_sweep_interval as a safety net while FastReclaim drains ReclaimQueue.
struct CandidateLoopConfig : ConfigBase<CandidateLoopConfig> {
  CONFIG_HOT_UPDATED_ITEM(interval, 30_s, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(reclaim_sweep_interval, 6_h, [](Duration t) { return t > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(concurrency, 64u, ConfigCheckers::checkPositive);
  // Short check/reclaim steps keep a large table from delaying smaller tables.
  CONFIG_HOT_UPDATED_ITEM(pages_per_chain, 1u, ConfigCheckers::checkPositive);
};

struct CompactionLoopConfig : ConfigBase<CompactionLoopConfig> {
  CONFIG_HOT_UPDATED_ITEM(interval, 30_s, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(concurrency, 32u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(window_bytes, 64_MB, [](Size size) { return size > 0; });
};

// Stats scans a table that saw Pendings since its last scan once this long has passed since that scan completed:
// interval for a table without a journal (slow_scan_interval if its last scan took longer than slow_scan_threshold),
// calibrate_interval for a table counted by the journal, which only needs its drift corrected. Zero disables scans
// of that kind of table. A table without Pendings scans after max_interval, for changes that leave none (tombstones,
// empty values). A journaled table still at the zero counts of its creation first calibrates first_scan_after its
// creation; a table without statistics scans at once.
struct StatsLoopConfig : ConfigBase<StatsLoopConfig> {
  CONFIG_HOT_UPDATED_ITEM(interval, 1_h, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(slow_scan_threshold, 5_min, [](Duration t) { return t > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(slow_scan_interval, 2_h, [](Duration t) { return t > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(calibrate_interval, 2_d, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(max_interval, 7_d, [](Duration t) { return t > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(first_scan_after, 1_h, [](Duration t) { return t >= 0_s; });
  // Sampling: if a table's last scan counted more live keys than sample_above_keys or more SSD MetaChunk bytes than
  // sample_above_meta_bytes, its next scan reads only one SSD key chain in sample_every and scales the key counts up;
  // HDD is read in full (TableStatsScan::sampleEvery).
  CONFIG_HOT_UPDATED_ITEM(sample_above_keys, uint64_t(5'000'000'000));
  CONFIG_HOT_UPDATED_ITEM(sample_above_meta_bytes, Size(64_GB));
  CONFIG_HOT_UPDATED_ITEM(sample_every, 64u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(concurrency, 16u, ConfigCheckers::checkPositive);
};

// Leak sweeps of tables counted by the stats journal, which run no Candidate checks: a sweep lists the table's HDD
// Blobs and retires the Footer entries no KeyRecord references. A table's first sweep starts at once; interval is the
// wait its result adapts (afterwards each table adapts the wait kept in its progress record, so a hot update only
// affects tables without one), 0 disables the loop. A clean sweep (no errors, retired at most clean_ratio of the
// entries it checked) doubles the wait; one that retired more halves it; one with errors, or that checked nothing,
// keeps it. The wait stays within [min_interval, max_interval].
struct LeakSweepLoopConfig : ConfigBase<LeakSweepLoopConfig> {
  CONFIG_HOT_UPDATED_ITEM(interval, 7_d, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(min_interval, 1_d, [](Duration t) { return t > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(max_interval, 30_d, [](Duration t) { return t > 0_s; });
  CONFIG_HOT_UPDATED_ITEM(clean_ratio, 0.0001, [](double r) { return r >= 0 && r <= 1; });
  // Chunks younger than this (at least pending_timeout_s) wait for a later sweep: with no storage fence, the age is
  // what keeps a late write from landing after the check.
  CONFIG_HOT_UPDATED_ITEM(min_age, 1_d, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(concurrency, 8u, ConfigCheckers::checkPositive);
};

// Purge advances expired deleted tables (`now >= expireAtUs`) to `kPurged`, removes their HDD Blobs and SSD records in
// bounded steps, verifies zero records remain, and removes their Catalog entries. `interval` is the wait before
// re-sweeping a table whose post-delete verification still found records; 0 disables automatic purge.
struct PurgeLoopConfig : ConfigBase<PurgeLoopConfig> {
  CONFIG_HOT_UPDATED_ITEM(interval, 1_min, [](Duration t) { return t >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(concurrency, 8u, ConfigCheckers::checkPositive);
};

// The service takes a snapshot of these settings for every step; only threads is startup-only. Each loop reads its own
// section plus the shared settings at the top. SDK clients accept this section but never start maintenance.
// Intervals apply after a full round over a table, not between pages; a zero interval disables a loop.
class ServiceConfig : public ConfigBase<ServiceConfig> {
 public:
  CONFIG_HOT_UPDATED_ITEM(tables, std::vector<std::string>{});  // Empty discovers all Catalog tables.
  CONFIG_ITEM(threads, 32u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(page_size, 256u, [](uint32_t n) { return n && n <= kMaxTableScanPageSize; });
  CONFIG_HOT_UPDATED_ITEM(pages_per_chain, 8u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(batch_timeout, 5_min, [](Duration t) { return t > 0_s && t <= 5_min; });
  CONFIG_HOT_UPDATED_ITEM(reclaim, true);  // A step under way finishes under its original setting.
  // Candidate, Reclaim and Compaction skip a table whose last round listed no Candidates, as long as nothing that can
  // create one was seen since that round started (Pendings, or Candidates written by Compaction or a leak sweep).
  // After idle_table_max_skip without a round the table runs one anyway, for changes the service does not see, such
  // as Candidates written by the CLI. Zero never skips.
  CONFIG_HOT_UPDATED_ITEM(idle_table_max_skip, 1_d, [](Duration t) { return t >= 0_s; });
  // Compaction's source threshold; Pending collection registers closed, fully published Chunks by the same rule.
  CONFIG_HOT_UPDATED_ITEM(compact_utilization_percent, 50u, [](uint32_t n) { return n && n <= 100; });

  CONFIG_OBJ(pending, PendingLoopConfig);
  CONFIG_OBJ(candidate, CandidateLoopConfig);
  CONFIG_OBJ(compaction, CompactionLoopConfig);
  CONFIG_OBJ(stats, StatsLoopConfig);
  CONFIG_OBJ(leak_sweep, LeakSweepLoopConfig);
  CONFIG_OBJ(purge, PurgeLoopConfig);

 public:
  // A dedicated Candidate loop owns reclamation; otherwise compaction handles empty sources.
  bool reclaimInCompaction() const { return reclaim() && candidate().interval() == 0_s; }

  // Separate cursors keep first observations from delaying due reclamation. FastReclaim and the low-frequency full
  // Reclaim sweep partition candidateReclaimConcurrency(), so check + fastReclaim + reclaimSweep == total.
  uint32_t candidateReclaimConcurrency() const {
    const uint32_t total = candidate().concurrency();
    if (!reclaim() || total == 1) return 0;
    return total - std::max(1u, total / 4);
  }
  uint32_t candidateFastReclaimConcurrency() const {
    const uint32_t reclaimBudget = candidateReclaimConcurrency();
    if (reclaimBudget < 2) {
      return 0;
    }
    return reclaimBudget - std::max(1u, reclaimBudget / 4);
  }
  uint32_t candidateReclaimSweepConcurrency() const {
    return candidateReclaimConcurrency() - candidateFastReclaimConcurrency();
  }
  uint32_t candidateCheckConcurrency() const { return candidate().concurrency() - candidateReclaimConcurrency(); }
};

}  // namespace hf3fs::blob_kv::maintenance
