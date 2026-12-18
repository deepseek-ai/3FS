#pragma once

#include <algorithm>
#include <cstdint>
#include <limits.h>
#include <limits>
#include <map>
#include <string_view>

#include "analytics/StructuredTraceLog.h"
#include "client/storage/StorageClient.h"
#include "common/kv/TransactionRetry.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/Duration.h"
#include "common/utils/PriorityCoroutinePool.h"
#include "common/utils/Size.h"
#include "core/user/UserCache.h"
#include "fbs/meta/ValueCache.h"
#include "meta/base/Concurrency.h"
#include "meta/base/RootAccess.h"
#include "meta/components/AtimeTracker.h"
#include "meta/components/BalancedChainAllocator.h"
#include "meta/components/Distributor.h"
#include "meta/components/Forward.h"
#include "meta/components/ReadSessionConfig.h"
#include "meta/components/SessionManager.h"
#include "meta/event/Event.h"
#include "meta/store/Utils.h"
#include "meta_cache_directory/client/CacheClient.h"

namespace hf3fs::meta::server {

using kv::TransactionRetry;

struct GcDelayStep : ConfigBase<GcDelayStep> {
  // Inclusive lower bound of disk usage, in [0, 1].
  CONFIG_ITEM(used_ratio, 0.0, [](double v) { return v >= 0.0 && v <= 1.0; });
  CONFIG_ITEM(delay, 5_min, [](Duration v) { return v >= 0_s; });

 public:
  static bool checkSteps(const std::vector<GcDelayStep> &steps) {
    if (!steps.empty() && steps.front().used_ratio() != 0.0) return false;
    for (size_t i = 0; i < steps.size(); ++i) {
      const auto &step = steps[i];
      if (!(step.used_ratio() >= 0.0 && step.used_ratio() <= 1.0) || step.delay() < 0_s) return false;
      if (i && (step.used_ratio() <= steps[i - 1].used_ratio() || step.delay() > steps[i - 1].delay())) return false;
    }
    return true;
  }
};

struct GcConfig : ConfigBase<GcConfig> {
  // Entry/retry transfers stay bounded independently of directory walks and file tasks.
  static constexpr size_t kMaxTransferBatchSize = 4096;
  static constexpr size_t kMaxTransferBatchBytes = 1024 * 1024;
  static constexpr size_t kMaxFileBatchSize = 1024;
  static constexpr size_t kMaxDirectoryEntryBatch = 1024;

  static std::vector<GcDelayStep> defaultDelaySteps() {
    std::vector<GcDelayStep> steps;
    for (auto [usedRatio, delay] :
         {std::pair{0.0, 12_h}, {0.50, 6_h}, {0.75, 1_h}, {0.85, 30_min}, {0.90, 5_min}, {0.95, 1_min}}) {
      auto &step = steps.emplace_back();
      step.set_used_ratio(usedRatio);
      step.set_delay(delay);
    }
    return steps;
  }

  CONFIG_HOT_UPDATED_ITEM(enable, true);
  // Base scan cadence. Empty/error scans back off up to max(scan_interval, 5s).
  CONFIG_HOT_UPDATED_ITEM(scan_interval, 200_ms);
  // Tasks in flight per queue shard, not files; also the upper bound of one scan.
  // Refill near half capacity (earlier if worker concurrency is higher), rather than on every completion.
  // Keep it above gc_directory_concurrent: directory tasks rotate at their quota only for tasks
  // already dispatched to the worker pool.
  CONFIG_HOT_UPDATED_ITEM(scan_batch, 128, ConfigCheckers::checkPositive);
  // Entry/retry and legacy transfers are independently bounded by count and a 1 MiB payload budget.
  CONFIG_HOT_UPDATED_ITEM(transfer_batch_size, 128ul, [](size_t n) { return n > 0 && n <= kMaxTransferBatchSize; });
  CONFIG_HOT_UPDATED_ITEM(remove_chunks_batch_size, 32);
  CONFIG_HOT_UPDATED_ITEM(gc_file_delay, 5_min);
  // Read-report protection keeps this minimum for ordinary deletions, even under space pressure.
  CONFIG_ITEM(normal_gc_min_delay, 10_min, [](Duration v) { return v >= 0_s; });
  // Maximum age of any GC space sample, including successful current replies. Failures never renew it.
  // Without a valid sample, active nodes trigger fallback and inactive nodes are ignored.
  // 0 disables history reuse; current replies then expire after statfs_cache_time.
  CONFIG_HOT_UPDATED_ITEM(space_sample_ttl, 15_min, [](Duration v) { return v >= 0_s; });
  // Empty keeps gc_file_delay and the legacy low-free-space threshold. Missing fields
  // use the default steps, including when upgrading an older configuration. The blob lane
  // adds its extra delay to this base even with empty steps.
  CONFIG_HOT_UPDATED_ITEM(gc_file_delay_steps, defaultDelaySteps(), GcDelayStep::checkSteps);
  CONFIG_HOT_UPDATED_ITEM(gc_file_concurrent, 32ul, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(gc_directory_delay, 5_min);
  // Independent policy for ordinary directories, with the same default steps as files; empty uses gc_directory_delay.
  CONFIG_HOT_UPDATED_ITEM(gc_directory_delay_steps, defaultDelaySteps(), GcDelayStep::checkSteps);
  CONFIG_HOT_UPDATED_ITEM(gc_directory_concurrent, 4ul, [](size_t n) {
    return n > 0 && n <= std::numeric_limits<uint32_t>::max();
  });
  // Entries reclaimed across directories in one DFS transaction (clamped to 1..1024).
  // Descents do not consume this budget; navigation steps and elapsed time are bounded separately.
  CONFIG_HOT_UPDATED_ITEM(gc_directory_entry_batch, 256ul);
  // Entries a unit reclaims below a directory before idle permits may split that directory. A
  // smaller subtree stays with one unit: a split adds transactions for the shared directory. The
  // count is in memory, so a replan or requeue starts it again. 0 disables splitting: every tree
  // runs as a single DFS, and only different tasks run in parallel.
  CONFIG_HOT_UPDATED_ITEM(gc_directory_split_threshold, 16384ul);
  // Files per chunk-removal job of a small-file batch; one worker slot drives this many concurrent
  // removals while a task from any larger class drives one.
  CONFIG_HOT_UPDATED_ITEM(gc_batch_job_size, 4ul);
  // Child inodes of a directory page read concurrently ahead of their mutations (at least 1).
  CONFIG_HOT_UPDATED_ITEM(gc_batch_read_concurrent, 4ul);
  // Concurrent ancestor inode/dentry reads when validating a directory task's path (at least 1).
  CONFIG_HOT_UPDATED_ITEM(gc_directory_path_read_concurrent, 16ul);
  // Small files per execution task. Each larger file gets its own worker task.
  CONFIG_HOT_UPDATED_ITEM(gc_file_batch_size, 64ul, [](size_t n) { return n > 0 && n <= kMaxFileBatchSize; });
  // Work items (removals or path recoveries) across all roots in a directory task before it
  // re-queues its remaining roots, if another directory task waits for a worker, a hot shrink left
  // more permits held than allowed, or the memory-mode session snapshot has expired; otherwise the
  // quota renews, and the next batch stops the task if its queue record is gone. Walks resume from
  // the surviving directory tree.
  CONFIG_HOT_UPDATED_ITEM(gc_directory_quota, 100000ul, ConfigCheckers::checkPositive);
  // Period of the event log records a directory task writes about the root it is reclaiming. A root
  // running longer logs its progress once per period; a requeue or failure always logs, however short
  // the run, and so does the end of a root that logged or ran before. Counts are totals over every
  // execution of the root, persisted at each requeue. 0 disables the records.
  CONFIG_HOT_UPDATED_ITEM(gc_directory_progress_interval, 60_s);
  CONFIG_HOT_UPDATED_ITEM(retry_delay, 10_min);
  // Legacy mode: disable base delay if the least-free data disk has less than 5% free.
  CONFIG_HOT_UPDATED_ITEM(gc_delay_free_space_threshold, 5);
  CONFIG_HOT_UPDATED_ITEM(check_session, true);
  // Memory mode relies on complete periodic session scans and the grace period below;
  // it never falls back to per-file FDB reads. Select the mode before starting Meta.
  CONFIG_ITEM(session_check_mode, std::string("memory"), [](const auto &v) { return v == "fdb" || v == "memory"; });
  // Cluster-wide entry/scan safety bounds. Increasing them requires draining admitted directory tasks.
  CONFIG_ITEM(session_check_grace, 30_s, [](Duration v) { return v >= 0_s; });
  CONFIG_ITEM(session_snapshot_max_age, 2_min, [](Duration v) { return v > 0_s; });
  // FDB mode only: for files whose dynamic stripe is enabled but has not yet grown to the layout's max stripe size,
  // skip the (range-scan) client session existence check once the file has been idle long enough
  // (mtime older than the threshold). A threshold of 0 disables skipping for that size class (always
  // check). Files at or above large_file_size always check the session. Only takes effect when check_session is true.
  CONFIG_HOT_UPDATED_ITEM(skip_session_check_small_file_mtime, 0_s);
  CONFIG_HOT_UPDATED_ITEM(skip_session_check_medium_file_mtime, 0_s);
  CONFIG_HOT_UPDATED_ITEM(distributed_gc, true);  // enqueue into any active node's writable shard

  // File execution thresholds, in ascending order. Each boundary belongs to the larger class.
  // The first two defaults correspond to the historical 32 and 128 chunks at 512KB/chunk.
  CONFIG_HOT_UPDATED_ITEM(small_file_size, 16_MB);
  CONFIG_HOT_UPDATED_ITEM(large_file_size, 64_MB);
  CONFIG_HOT_UPDATED_ITEM(xlarge_file_size, 1_GB);

  // Extra delay added to the base file delay, with at least this long after rmdir and between
  // scavenges. This is a correctness parameter (covers clients still writing with a cached
  // layout), so unlike the other GC delays it is NOT
  // disabled when free space is low. Must stay >= ~5x the fuse-side
  // blob_dir.revalidate_interval.
  CONFIG_HOT_UPDATED_ITEM(blob_dir_gc_delay, 30_min);

  // Concurrency is controlled by gc_file_concurrent / gc_directory_concurrent. The batch lane and
  // transaction priority of the legacy queues no longer exist.
  // recursive_perm_check: GC always requires recursive removal permission on directories, and
  // moves a directory the deleting user may not remove recursively to the orphan directory; one
  // that is empty and not immutable is removed.
  CONFIG_DEPRECATED(workers,
                    gc_batch_threshold,
                    gc_batch_min_delay,
                    gc_batch_concurrent,
                    gc_batch_page_size,
                    gc_batch_use_capacity,
                    gc_directory_entry_concurrent,
                    txn_low_priority,
                    recursive_perm_check);
  CONFIG_OBJ(executor, CPUExecutorGroup::Config, [](auto &c) {
    c.set_threadCount(16);
    c.set_strategy(CPUExecutorGroup::ExecutorStrategy::SHARED_QUEUE);
  });
  CONFIG_OBJ(retry_remove_chunks, storage::client::RetryOptions, [](auto &c) {
    c.set_init_wait_time(10_s);
    c.set_max_wait_time(10_s);
    c.set_max_retry_time(30_s);
  });
};

// Meta cache directory protocol. The write side is always on with FDB and MemKV: every
// write transaction tracks its INOD/DENT write set and declares fence conflicts.
// With all shards in BYPASS there are no directory registration RPCs. The read
// side is switched at runtime: with enable_read, stat and batchStat serve
// inodes and directory entries from the local cache and list serves raw
// name/value ranges from a separate cache, after validating them against the
// published per-bucket versions. Its automatic fills and the cached DataSync
// answer have their own hot switches below. The control records and
// transaction fences support both KV backends.
struct MetaCacheConfig : ConfigBase<MetaCacheConfig> {
  // A false -> true transition first obtains a fresh, safe FDB read version
  // asynchronously; cached reads remain bypassed until it succeeds. Entries
  // below that version cannot be reused or admitted, including list/EOF and
  // negative entries. Invalidation does not synchronously free the caches.
  // Every Meta must observe false before true; toggling never resets an audit fault.
  CONFIG_HOT_UPDATED_ITEM(enable_read, false);
  // The following only take effect while enable_read is on, and each can be
  // switched off on its own. Values that cached reads load are always admitted.
  // Switching a fill off also drops values admitted but not yet stored.
  // Admit the inodes and directory entries ordinary transactions read.
  CONFIG_HOT_UPDATED_ITEM(fill_on_read, true);
  // Admit the inodes and directory entries a transaction committed, without
  // reading them back. Needs directories that advertise commit-value caching.
  CONFIG_HOT_UPDATED_ITEM(fill_on_commit, true);
  // Answer a batch of DataSyncs from the cached inode, without a transaction,
  // when that inode proves the batch would change nothing persistent.
  CONFIG_HOT_UPDATED_ITEM(cached_data_sync, true);
  // Independently sample validated cache hits for a synchronous KV read on the
  // request's own transaction and directory revalidation. A confirmed mismatch
  // disables local cached reads until restart; hot updates never reset that
  // fault. Zero stops audits.
  CONFIG_HOT_UPDATED_ITEM(audit_sample_rate, 0.05, [](double v) { return v >= 0.0 && v <= 1.0; });
  // Audits never queue for admission; excess samples are counted as skipped.
  CONFIG_HOT_UPDATED_ITEM(audit_max_concurrency, 64ul, ConfigCheckers::checkPositive);
  // UNSAFE benchmark mode: trust local hits without Directory validation or
  // read permits. Concurrent remote writes may leave stale values visible.
  // Startup-only so returning to validated mode starts with empty caches.
  CONFIG_ITEM(unsafe_skip_validation_for_benchmark, false);
  // Local value cache budget; nothing is allocated up front.
  CONFIG_ITEM(capacity_bytes, 64_GB);
  // Value cache eviction (see ValueCache::EvictionConfig): LRU by default,
  // S3FIFO opt-in.
  CONFIG_OBJ(eviction, ValueCache::EvictionConfig);
  CONFIG_ITEM(shards, 4096ul, ConfigCheckers::checkPositive);
  // The listing range cache has its own budget so that a few large directories
  // cannot evict the inodes and entries every lookup needs.
  CONFIG_ITEM(list_capacity_bytes, 8_GB);
  CONFIG_ITEM(list_shards, 1024ul, ConfigCheckers::checkPositive);
  // Maximum entries per listing cache block and alignment for list limit
  // hints (capped at 4096 before alignment). EOF and hidden-entry filtering
  // may return a shorter page.
  // Any cursor remains valid, and servers need not use the same value.
  // Values above 4096 also enlarge the RPC page: one snapshot accumulates that
  // many entries before returning, increasing per-request memory and latency.
  CONFIG_ITEM(list_page_size, 32ul, ConfigCheckers::checkPositive);
  // Directory protocol client: RPC/RDMA transport, failure controller and
  // write registration maintenance.
  CONFIG_OBJ(client, meta_cache_directory::client::CacheClient::Config);
};

struct Config : ConfigBase<Config> {
  CONFIG_OBJ(root_access, RootAccessConfig);
  CONFIG_HOT_UPDATED_ITEM(readonly, false);
  CONFIG_HOT_UPDATED_ITEM(authenticate, false);
  CONFIG_HOT_UPDATED_ITEM(authenticate_allow_any_uid, false);
  // Historical compatibility keys are accepted but ignored.
  CONFIG_DEPRECATED(grv_cache, allow_directly_move_to_trash);

  CONFIG_OBJ(gc, GcConfig);
  CONFIG_OBJ(session_manager, SessionManager::Config);
  CONFIG_OBJ(read_sessions, ReadSessionConfig);
  CONFIG_OBJ(distributor, Distributor::Config);
  CONFIG_OBJ(forward, Forward::Config);
  CONFIG_OBJ(event_trace_log, analytics::StructuredTraceLog<MetaEventTrace>::Config);
  CONFIG_OBJ(top_inodes, TopK::Config);

  CONFIG_HOT_UPDATED_ITEM(max_symlink_depth, 4L, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(max_symlink_count, 10L, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(max_directory_depth, 64L, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(acl_cache_time, 15_s);
  CONFIG_HOT_UPDATED_ITEM(list_default_limit, 128);
  CONFIG_HOT_UPDATED_ITEM(sync_on_prune_session, false);
  CONFIG_HOT_UPDATED_ITEM(max_remove_chunks_per_request, 32u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(allow_stat_deleted_inodes, true);
  // Only the cached single-name stat fast path may trust caller-side parent access checks.
  // Ordinary stat, batchStatByPath and path/symlink resolution always check directory access.
  // Non-directory parent errors always remain enforced.
  CONFIG_HOT_UPDATED_ITEM(stat_check_parent, false);
  CONFIG_HOT_UPDATED_ITEM(ingore_length_hint, false);
  // Grant the writer credential at open/create(O_TRUNC) and trust the truncate of its
  // holder. Enable only after all meta servers revoke it on any other writable open.
  CONFIG_HOT_UPDATED_ITEM(otrunc_completion_hint, false);
  // Accept writable open/create without a write session. Such a writer is invisible to
  // GC's write-session check, to session pruning, to the writer credential (which it only
  // revokes) and to layout migration, so do not migrate files that may be written this way.
  CONFIG_HOT_UPDATED_ITEM(allow_sessionless_write_open, true);
  // Treat a truncate echoing the zero UUID as its caller's claim to be the only writer,
  // trusted as a valid credential is: the truncate version must match and the batch's
  // other length requests must stay within the target. The claim is not verified.
  CONFIG_HOT_UPDATED_ITEM(trust_zero_write_token, true);
  // Let DataSyncs asking for it leave exact EOF in the last storage chunk. Enable only
  // after all meta servers understand File::Flags::kLazyEof and storage returns
  // chunkTotalLen on the tail probe. Clients without lazy-EOF support read
  // the anchor as the length until the file is published. Turning it off publishes
  // each lazy file at its next length request. Only servers with it on fence write-session
  // removals against membership changes, so a membership change while servers disagree on
  // it (e.g. during a hot update) may leave a lazy anchor without writers until the file's
  // next length request.
  CONFIG_HOT_UPDATED_ITEM(lazy_eof, false);
  // Rounds explicit times and times sampled by meta; client clock samples are stored at 1us.
  CONFIG_HOT_UPDATED_ITEM(time_granularity, 1_us);
  // Automatic client clock samples farther ahead than this use the meta clock. Older samples are
  // allowed (e.g. delayed syncs/retries). 0 allows no future samples; explicit utimens is exempt.
  CONFIG_HOT_UPDATED_ITEM(client_time_max_ahead, 5_min, [](Duration v) { return v >= 0_s; });
  // Parent directory mtime/ctime on entry changes, at most once per this interval: each update writes
  // the parent inode and conflicts with concurrent entry changes in it. 0 turns the updates off; below
  // 100ms a busy directory would serialize on its own inode.
  CONFIG_HOT_UPDATED_ITEM(dir_time_granularity, 0_s, [](Duration v) { return v == 0_s || v >= 100_ms; });
  // Filesystem fallback [Q, G], applied only when allocating a NEW regular file whose
  // template has (0,0). Q is chunks per chain (1..254), G is width growth (2..254).
  // [0,0] keeps legacy allocation; [8,4] is the recommended progressive policy.
  // [255,255] forces legacy mapping; an explicit directory disable overrides the default.
  // Exactly one 255 is invalid. Materialized files always store resolved (0,0) or Q/G.
  // One atomic item prevents a hot update from exposing a mixed pair to allocators.
  CONFIG_HOT_UPDATED_ITEM(progressive_stripe_default, (std::vector<uint32_t>{0, 0}), [](const auto &v) {
    return v.size() == 2 && Layout::validStripePolicy(v[0], v[1]);
  });
  CONFIG_HOT_UPDATED_ITEM(dynamic_stripe, false);
  CONFIG_HOT_UPDATED_ITEM(dynamic_stripe_initial, 16u, ConfigCheckers::checkPositive);
  // When non-zero, the initial dynamic stripe is derived from this expected initial file size and
  // the file layout's chunk size (ceil(size / chunkSize)), and dynamic_stripe_initial is ignored.
  // Set to 0 to fall back to the legacy dynamic_stripe_initial behavior.
  CONFIG_HOT_UPDATED_ITEM(dynamic_stripe_initial_file_size, 4_MB);

  struct SuffixLess {
    using is_transparent = void;
    bool operator()(std::string_view left, std::string_view right) const {
      auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
      return std::ranges::lexicographical_compare(left, right, std::less<>{}, lower, lower);
    }
  };
  // Lowercase final extensions (including the dot) mapped to positive initial byte budgets.
  CONFIG_HOT_UPDATED_ITEM(dynamic_stripe_initial_file_size_by_suffix,
                          (std::map<std::string, Size, SuffixLess>{}),
                          [](const auto &rules) {
                            for (const auto &[suffix, size] : rules) {
                              if (size == 0 || suffix.size() < 2 || suffix.front() != '.' ||
                                  suffix.find_first_of("./ABCDEFGHIJKLMNOPQRSTUVWXYZ", 1) != std::string::npos)
                                return false;
                            }
                            return true;
                          });
  CONFIG_HOT_UPDATED_ITEM(dynamic_stripe_growth, 2u);

 public:
  // First use for a progressive file is an irreversible format upgrade: finish
  // correctness/compatibility testing and upgrade all inode-aware components first.
  // [0,0] is only a fallback; explicit Q/G can still enable progressive files.
  // Resetting defaults does not permit downgrading to versions without Q/G support.
  void resolveProgressiveStripe(Layout &layout) const {
    if (!layout.stripeQuotaChunks && !layout.stripeGrowthFactor) {
      const auto policy = progressive_stripe_default();
      layout.stripeQuotaChunks = policy[0];
      layout.stripeGrowthFactor = policy[1];
    }
    // Resolve after the fallback check: explicit disable must not become "inherit".
    layout.resolveProgressiveStripeDisable();
  }
  // UserInfo::groups come from the user store only for authenticated requests; otherwise they are what the client
  // sent, which FUSE leaves empty. A root token acting as any UID does not load them either.
  bool userGroupsTrusted() const { return authenticate() && !authenticate_allow_any_uid(); }
  uint32_t dynamicStripeInitial(const Layout &layout, std::string_view name) const {
    if (layout.progressiveStripe()) return 1;
    uint64_t expectedSize = dynamic_stripe_initial_file_size();
    const auto &rules = dynamic_stripe_initial_file_size_by_suffix();
    if (!rules.empty()) {
      const auto dot = name.rfind('.');
      if (dot != std::string_view::npos && dot > 0 && dot + 1 < name.size()) {
        if (auto rule = rules.find(name.substr(dot)); rule != rules.end()) expectedSize = rule->second;
      }
    }
    uint64_t chunkSize = layout.chunkSize;
    if (expectedSize != 0 && chunkSize != 0) {
      auto stripe = 1 + (expectedSize - 1) / chunkSize;
      return std::min<uint64_t>(stripe, layout.stripeSize);
    }
    return std::min(dynamic_stripe_initial(), layout.stripeSize);
  }
  CONFIG_HOT_UPDATED_ITEM(batch_stat_concurrent, 8u);
  CONFIG_HOT_UPDATED_ITEM(batch_stat_by_path_concurrent, 1u);
  CONFIG_HOT_UPDATED_ITEM(max_batch_operations, 4096u);
  // Deprecated compatibility option: inode allocation never sets the reserved engine bit.
  CONFIG_HOT_UPDATED_ITEM(enable_new_chunk_engine, false);

  // blob directory
  CONFIG_HOT_UPDATED_ITEM(enable_blob_dir, true);
  CONFIG_HOT_UPDATED_ITEM(allow_owner_change_immutable, false);

  // deperated
  CONFIG_HOT_UPDATED_ITEM(check_file_hole, false);
  CONFIG_OBJ(background_hole_checker, CoroutinesPoolBase::Config, [](CoroutinesPoolBase::Config &c) {
    c.set_coroutines_num(16);
    c.set_queue_size(4096);
  });

  CONFIG_HOT_UPDATED_ITEM(inodeId_check_unique, true);
  CONFIG_HOT_UPDATED_ITEM(inodeId_abort_on_duplicate, false);

  // Deprecated compatibility options: accepted but ignored. O_TRUNC never replaces an inode.
  CONFIG_HOT_UPDATED_ITEM(otrunc_replace_file, true);
  CONFIG_HOT_UPDATED_ITEM(otrunc_replace_file_threshold, 1_GB);

  // statfs
  CONFIG_HOT_UPDATED_ITEM(statfs_cache_time, 60_s);
  CONFIG_HOT_UPDATED_ITEM(statfs_update_interval, 5_s);
  CONFIG_HOT_UPDATED_ITEM(statfs_space_imblance_threshold, 5);

  // iflags
  // Deprecated: only controls acceptance of the legacy flag, not chain allocation.
  CONFIG_HOT_UPDATED_ITEM(iflags_chain_allocation, false);
  // Deprecated compatibility option: the legacy engine flag is inert.
  CONFIG_HOT_UPDATED_ITEM(iflags_chunk_engine, true);

  // recursive remove
  // Require an admin-whitelisted peer for recursive removes issued as UID 0.
  // Disabling this permits rw peers; ro peers remain blocked and root moveToTrash
  // still requires admin. User authentication and inode permissions still apply.
  CONFIG_HOT_UPDATED_ITEM(recursive_remove_root_requires_admin, true);
  CONFIG_HOT_UPDATED_ITEM(recursive_remove_check_owner, true);
  CONFIG_HOT_UPDATED_ITEM(recursive_remove_perm_check, (size_t)1024);

  // idempotent operation
  CONFIG_HOT_UPDATED_ITEM(idempotent_record_expire, 30_min);
  CONFIG_HOT_UPDATED_ITEM(idempotent_record_clean, 1_min);
  CONFIG_HOT_UPDATED_ITEM(idempotent_remove, true);
  CONFIG_HOT_UPDATED_ITEM(idempotent_rename, false);

  // Per-server sync/close responses that queried storage length. Zero limits disable caching.
  CONFIG_ITEM(sync_close_result_cache_max_entries, size_t{1'000'000});
  CONFIG_ITEM(sync_close_result_cache_ttl, 10_min, [](Duration ttl) { return ttl >= 0_s && ttl <= 10_min; });

  CONFIG_OBJ(meta_cache, MetaCacheConfig);

  CONFIG_HOT_UPDATED_ITEM(operation_timeout, 5_s);

  // Per-meta file length queries, including storage RPCs and retries. Match the semaphore capacity.
  CONFIG_HOT_UPDATED_ITEM(query_length_concurrency, 2048ul, [](size_t v) { return v > 0 && v <= kMaxMetaConcurrency; });
  // Admission has its own budget; the FileHelper operation deadline starts after admission.
  CONFIG_HOT_UPDATED_ITEM(query_length_queue_timeout, 1_s, [](Duration v) { return v >= 0_s; });
  // Tail-chunk point reads of lazy-EOF files have their own permits, so a backlog of
  // full length queries cannot starve them. Admission uses query_length_queue_timeout.
  CONFIG_HOT_UPDATED_ITEM(query_tail_concurrency, 2048ul, [](size_t v) { return v > 0 && v <= kMaxMetaConcurrency; });

  // only for test
  CONFIG_HOT_UPDATED_ITEM(test_random_layout_version, false);

  CONFIG_OBJ(retry_transaction, TransactionRetry);
  CONFIG_OBJ(retry_remove_chunks, storage::client::RetryOptions, [](auto &c) {
    c.set_init_wait_time(10_s);
    c.set_max_wait_time(10_s);
    c.set_max_retry_time(30_s);
  });

  CONFIG_OBJ(user_cache, core::UserCache::Config);
  CONFIG_OBJ(balanced_chain_allocator, BalancedChainAllocator::Config);

  CONFIG_OBJ(atime, AtimeTracker::Config);

 public:
  Result<Void> overallValidate() const override {
    if (read_sessions().enable() &&
        gc().normal_gc_min_delay() <= read_sessions().ttl() + read_sessions().max_report_age() + 10_s) {
      return makeError(StatusCode::kConfigValidateFailed,
                       "normal_gc_min_delay must exceed read-session ttl + max_report_age + 10s");
    }
    return Void{};
  }
};

}  // namespace hf3fs::meta::server
