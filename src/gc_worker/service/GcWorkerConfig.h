#pragma once

#include <optional>
#include <string_view>

#include "analytics/StructuredTraceLog.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/mgmtd/MgmtdClientForServer.h"
#include "client/storage/StorageClient.h"
#include "common/net/Client.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/Size.h"
#include "gc_worker/protocol/EventLog.h"
#include "gc_worker/service/GcWorkerTypes.h"

namespace hf3fs::gc_worker::server {

/// Parse a "HH:MM" wall-clock time into minutes since midnight.  Returns
/// std::nullopt when the text is not of that form or out of range.  With
/// @param allowEndOfDay, "24:00" is accepted as 1440 minutes so an exclusive
/// window end can point at midnight.
inline std::optional<uint32_t> parseClockMinute(std::string_view text, bool allowEndOfDay = false) {
  auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
  if (text.size() != 5 || text[2] != ':' || !isDigit(text[0]) || !isDigit(text[1]) || !isDigit(text[3]) ||
      !isDigit(text[4])) {
    return std::nullopt;
  }
  auto hour = static_cast<uint32_t>((text[0] - '0') * 10 + (text[1] - '0'));
  auto minute = static_cast<uint32_t>((text[3] - '0') * 10 + (text[4] - '0'));
  if (minute >= 60) {
    return std::nullopt;
  }
  if (hour == 24) {
    return allowEndOfDay && minute == 0 ? std::optional<uint32_t>{24 * 60} : std::nullopt;
  }
  if (hour >= 24) {
    return std::nullopt;
  }
  return hour * 60 + minute;
}

/// Time-of-day rule that enlarges the delete batch size.  While the configured
/// window is active in the host's local time zone, gc_delete_batch_size is multiplied
/// so one conditional-remove call carries more blobs.  This changes neither the
/// per-round eviction budget nor the boost trigger; boost mode scales the enlarged
/// batch size.
class GcDeleteBatchWindowConfig : public ConfigBase<GcDeleteBatchWindowConfig> {
 public:
  // Enable the rule.  When disabled, gc_delete_batch_size is used as-is.
  CONFIG_HOT_UPDATED_ITEM(enable, true);

  // Window start time of day in the host's local time zone, inclusive, "HH:MM".
  CONFIG_HOT_UPDATED_ITEM(start_time, String{"00:00"}, [](const String &v) { return parseClockMinute(v).has_value(); });

  // Window end time of day in the host's local time zone, exclusive, "HH:MM";
  // "24:00" means end of day.  A start later than the end wraps over midnight, and equal
  // start/end values make an empty window that is never active.
  CONFIG_HOT_UPDATED_ITEM(end_time, String{"07:00"}, [](const String &v) {
    return parseClockMinute(v, /*allowEndOfDay=*/true).has_value();
  });

  // Factor applied to gc_delete_batch_size while the window is active.  Must be
  // positive; the resulting batch size saturates at the uint32 maximum.
  CONFIG_HOT_UPDATED_ITEM(multiplier, 2u, [](uint32_t v) { return v > 0; });
};

/// A GC rule combining a capacity budget with an optional STATE idle-time limit.
/// The specified tables and any matched undefined tables share
/// capacity_ratio * chain_capacity_limit bytes;
/// the global watermark rule is evaluated separately.
class GcRuleConfig : public ConfigBase<GcRuleConfig> {
 public:
  // Table names this rule applies to.
  CONFIG_ITEM(tables, std::vector<String>{});
  // Also match blobs whose physical table is absent from the KvCacheClient effective table snapshot.
  // Virtual tables backed by a configured physical table are still defined.
  CONFIG_ITEM(match_undefined_tables, false);
  // Maximum fraction of chain capacity limit these tables may occupy.
  CONFIG_ITEM(capacity_ratio, double{1.0}, [](double v) { return v >= 0.0 && v <= 1.0; });
  // Maximum time a matching STATE blob may remain unused, based on its merged
  // effective access time (including a still-valid secondary timestamp).
  // Expired STATE blobs are evicted even if capacity is available. 0s disables.
  CONFIG_ITEM(state_max_idle_time, 0_s, [](Duration v) { return v >= 0_s; });
  // Optional user type this rule applies to.  When specified, the rule is only applied to chains whose most recent
  // access (read or write) was by a user of this type.  This allows different GC policies for different user types,
  // e.g. more aggressive eviction for API users and more lenient retention for web users.  When set to ANY (the
  // default), the rule applies to all chains regardless of user type.
  CONFIG_HOT_UPDATED_ITEM(user_type, UserType::ANY);
};

class ReuseRuleConfig : public ConfigBase<ReuseRuleConfig> {
 public:
  // blob_type of the entry
  CONFIG_ITEM(blob_type, BlobType::ANY);
  // user_type of the entry
  CONFIG_ITEM(user_type, UserType::ANY);
  // access_count of the entry
  CONFIG_ITEM(access_count, uint64_t{0});
  // the lower bound of the block depth of the entry
  CONFIG_ITEM(depth_lower_bound, uint64_t{0});
  // the lower bound of the evict age (current_time - last_access_time) of the entry
  CONFIG_ITEM(evict_age_lower_bound, 0_s);
};

// Used to calculate priority of each entry
// entries with low priority are evicted first
class GcPriorityCalcRuleConfig : public ConfigBase<GcPriorityCalcRuleConfig> {
 public:
  // Table names this rule applies to.
  CONFIG_HOT_UPDATED_ITEM(tables, std::vector<String>{});
  // reuse rules
  CONFIG_HOT_UPDATED_ITEM(reuse_rules, std::vector<ReuseRuleConfig>{});

 public:
  bool operator==(const GcPriorityCalcRuleConfig &o) const {
    return tables() == o.tables() && reuse_rules() == o.reuse_rules();
  }

  bool operator!=(const GcPriorityCalcRuleConfig &o) const { return !(*this == o); }
};

/// Boost-mode deletion for chains with an eviction backlog larger than
/// gc_evict_size_limit_per_chain.  While active, Phase 3 scales the delete batch
/// size with the backlog ratio (capped at 2x) and keeps several conditional-remove
/// batches in flight so the chain reaches its per-round eviction budget faster.
class GcDeleteBoostConfig : public ConfigBase<GcDeleteBoostConfig> {
 public:
  // Enable boost mode.  When disabled, Phase 3 always deletes serially with
  // gc_delete_batch_size, regardless of how much the chain has to delete.
  CONFIG_HOT_UPDATED_ITEM(enable, false);

  // Cap on how much the backlog ratio may enlarge the base delete batch size
  // while boosted.  Must be >= 1.0; 1.0 keeps the base batch size.
  CONFIG_HOT_UPDATED_ITEM(max_batch_ratio, 2.0, [](double v) { return v >= 1.0; });

  // Maximum number of conditional-remove batches kept in flight for one chain.
  // 1 keeps deletion serial.  Must be positive.
  CONFIG_HOT_UPDATED_ITEM(max_concurrency, 4u, [](uint32_t v) { return v > 0; });

  // Multiplier applied to gc_evict_size_limit_per_chain while boost mode is
  // active, so a boosted chain may delete this many times its normal per-round
  // budget.  1.0 keeps the base budget.  Must be >= 1.
  CONFIG_HOT_UPDATED_ITEM(evict_size_limit_multiplier, 2.0, [](double v) { return v >= 1.0; });
};

class VirtualTableMappingConfig : public ConfigBase<VirtualTableMappingConfig> {
 public:
  // the table mapped from
  CONFIG_ITEM(source_table_names, std::vector<String>{});

  // the name of virtual table
  CONFIG_ITEM(virtual_table_name, String{});

  // only username matching one of these prefixes are mapped
  CONFIG_ITEM(user_id_prefixes, std::vector<String>{});

  // Optional userAttrs["uid"] hash bucket range [begin, end).  A blob matches when
  // int(md5(uid).hexdigest(), 16) % 8192 is in this range.  The range
  // is disabled when begin == end.
  CONFIG_ITEM(raw_user_id_bucket_begin, uint32_t{0}, [](uint32_t v) { return v <= 8192; });
  CONFIG_ITEM(raw_user_id_bucket_end, uint32_t{0}, [](uint32_t v) { return v <= 8192; });

  CONFIG_ITEM(user_type, String{});
};

class GcWorkerConfig : public ConfigBase<GcWorkerConfig> {
 public:
  CONFIG_OBJ(background_client, net::Client::Config);
  CONFIG_OBJ(mgmtd_client, ::hf3fs::client::MgmtdClientForServer::Config);

  // Storage client for lightweight operations (spaceInfo queries for capacity computation).
  CONFIG_OBJ(storage_client, storage::client::StorageClient::Config, [](storage::client::StorageClient::Config &c) {
    c.set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
    c.net_client().set_default_compression_level(1u);
  });

  // KvCache client for blob listing and removal.
  // Storage requests carry the fixed GC worker UID by default.
  CONFIG_OBJ(kvcache_client, kvcache::KvCacheClientConfig, [](kvcache::KvCacheClientConfig &c) {
    c.set_uid(storage::kGcWorkerUid);
  });

  // Known table names and layouts come from KvCacheClient's accepted table snapshot.
  // Undefined tables are discovered on every locally owned CR chain.

  // Interval between GC scan cycles.
  CONFIG_HOT_UPDATED_ITEM(gc_scan_interval, 300_s);

  // Implicit global rule: maximum fraction of chain capacity that configured
  // and virtual tables may jointly occupy. Always active regardless of gc_rules.
  // Default 0.9 means blobs are evicted when total usage exceeds 90% of capacity.
  CONFIG_HOT_UPDATED_ITEM(gc_watermark_ratio, 0.9, [](double v) { return v >= 0.0 && v <= 1.0; });

  // Maximum number of blobs to delete per batch in a single conditional remove call.
  CONFIG_HOT_UPDATED_ITEM(gc_delete_batch_size, 128u);

  // Maximum bytes to evict per chain per scan cycle.  Once the cumulative
  // evicted size reaches this limit the chain stops deleting and yields so
  // other chains can make progress.  0 means unlimited.
  CONFIG_HOT_UPDATED_ITEM(gc_evict_size_limit_per_chain, 100_GB);

  // Boost mode: a chain whose delete candidates exceed gc_evict_size_limit_per_chain
  // deletes faster by growing the batch size and using concurrent removes.
  // All parameters are hot-updated and apply from the next chain scan round.
  CONFIG_OBJ(gc_delete_boost, GcDeleteBoostConfig);

  // Time-of-day batch size rule: inside the configured local-time window each
  // delete batch is multiplier times gc_delete_batch_size.  Hot-updated and
  // evaluated anew for every chain round.
  CONFIG_OBJ(gc_delete_batch_window, GcDeleteBatchWindowConfig);

  // Maximum number of blobs to list per page in a single listBlobs call.
  CONFIG_HOT_UPDATED_ITEM(gc_list_batch_size, 524288u);

  // Maximum number of GcChunks to inspect per scanAndGC call.
  CONFIG_HOT_UPDATED_ITEM(gc_scan_batch_size, 524288u);

  // Whether to abort the GC process for a chain when the merge phase (Phase 2)
  // fails to retrieve access time information from non-head serving targets.
  // When enabled, if any listBlobs call to a non-head target fails, the chain's
  // GC is aborted and waits for the next GC cycle.
  CONFIG_HOT_UPDATED_ITEM(abort_on_merge_failure, true);

  // When enabled, skip listBlob operations (both Phase 1 and Phase 2) for
  // targets that reside on disks hosting chains in SYNCING state.  Syncing
  // targets generate heavy disk I/O that can slow down listBlob queries on
  // the same disk, so deferring GC scanning reduces latency impact.  The
  // chain will be retried in the next scan cycle.  Default is disabled.
  CONFIG_HOT_UPDATED_ITEM(skip_list_on_syncing_disk, false);

  // Number of top hotspot root keys to report per table in GcTableStats.hotspots.
  // Hotspots are ranked by totalSize (descending).  0 disables hotspot computation.
  CONFIG_HOT_UPDATED_ITEM(hotspot_topk, uint32_t{10});

  // Maximum allowed bytes per root key on a chain.  When a root's total
  // size across all tables exceeds this threshold, an oversized-root rule
  // is created: youngest blobs are retained up to this budget, oldest blobs
  // beyond it are evicted (same logic as table-level gc_rules).
  // 0 disables this rule.
  CONFIG_HOT_UPDATED_ITEM(hotspot_evict_threshold, 0_B);

  // Whether to enable GC scanning.
  CONFIG_HOT_UPDATED_ITEM(enable_gc, true);

  // Whether to actually evict (delete) blobs. When false, the GC worker
  // still scans and reports status but does not remove any chunks.
  CONFIG_HOT_UPDATED_ITEM(enable_evict, false);

  // How long the secondary timestamp (from check operations) extends a blob's
  // effective access time.  If the secondary timestamp is within this duration
  // of the current time, accessTime = max(primary, secondary); otherwise only
  // the primary timestamp (real read access) is used.
  CONFIG_HOT_UPDATED_ITEM(secondary_ts_valid_duration, 600_s);

  // Blobs with length >= this threshold (bytes) are considered "large" and
  // receive an age boost (their sort time is shifted forward) so they are
  // less likely to be evicted.  0 disables the large-blob boost.
  CONFIG_HOT_UPDATED_ITEM(large_blob_threshold, uint64_t{0});

  // How much to boost the sort time for large blobs.  A large blob's
  // eviction sort time = accessTime + large_blob_age_boost, making it
  // appear more recently accessed and thus retained longer.
  CONFIG_HOT_UPDATED_ITEM(large_blob_age_boost, 600_s);

  // Optional fixed disk capacity used across all disks when computing per-target
  // capacity limits.  0 uses each disk's physical capacity reported by storage
  // nodes.  An override exceeding the physical capacity logs DFATAL and uses the
  // physical capacity in release builds.
  CONFIG_HOT_UPDATED_ITEM(disk_capacity_override, 0_B);

  // Per-chain-table disk capacity ratio.  Maps ChainTableId (as string, e.g. "1")
  // to the fraction of disk capacity that chains in that table may use (0.0–1.0).
  // Chain tables NOT listed here share the remaining disk capacity equally.
  // For example, {"1": 0.6, "2": 0.2} means table 1 gets 60%, table 2 gets 20%,
  // and all other tables share the remaining 20%.
  // The sum of all ratios must not exceed 1.0.
  CONFIG_HOT_UPDATED_ITEM(chain_table_capacity_ratio, (std::map<std::string, double>{}));

  // Per-table rules. Each rule specifies a shared capacity budget and an
  // optional STATE idle-time limit. A blob is retained only if all matching
  // rules permit it, regardless of their order.
  // The implicit watermark rule (using gc_watermark_ratio, covering all
  // configured/virtual tables) is always active as the first rule. Undefined
  // tables are scanned but evicted only through explicit rules. When gc_rules is empty,
  // only this watermark rule applies.
  CONFIG_HOT_UPDATED_ITEM(gc_rules, std::vector<GcRuleConfig>{});

  // Per-table priority calculator. Each rule contains a set of conditions (access_count, evict_age, etc.)
  // to calculate priorities of each blob entry.
  CONFIG_OBJ(priority_calc_rules, GcPriorityCalcRuleConfig);

  // Rules to map some of users from tables to virtual tables.
  CONFIG_HOT_UPDATED_ITEM(virtual_table_mappings, std::vector<VirtualTableMappingConfig>{});

  // Directory path of blob changes log (new blobs, evicted blobs)
  CONFIG_HOT_UPDATED_ITEM(blob_change_log_dir_path, String{});

  // number of blob change log in buffer
  CONFIG_HOT_UPDATED_ITEM(blob_change_log_buffer_capacity, uint64_t{10000000});

  // time interval lower bound for dumping blob change log
  CONFIG_HOT_UPDATED_ITEM(blob_change_log_time_interval, 1_d);

  // Coroutine pool for concurrent per-chain GC processing.
  CONFIG_OBJ(gc_pool, DynamicCoroutinesPool::Config, [](DynamicCoroutinesPool::Config &c) {
    c.set_queue_size(256u);
    c.set_threads_num(16ul);
    c.set_coroutines_num(64u);
  });

  CONFIG_OBJ(event_trace_log, analytics::StructuredTraceLog<GcWorkerEventTrace>::Config);
};

}  // namespace hf3fs::gc_worker::server
