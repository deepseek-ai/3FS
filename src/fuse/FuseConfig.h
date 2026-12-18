#pragma once

#include "client/meta/MetaClientImpl.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/ApplicationBase.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/Duration.h"

namespace hf3fs::fuse {
struct FuseConfig : public ConfigBase<FuseConfig> {
#ifdef ENABLE_FUSE_APPLICATION
  CONFIG_OBJ(common, ApplicationBase::Config);
#else
  CONFIG_ITEM(cluster_id, "");
  CONFIG_ITEM(token_file, "");
  CONFIG_ITEM(mountpoint, "");
  CONFIG_ITEM(allow_other, true);
  CONFIG_OBJ(ib_devices, net::IBDevice::Config);
  CONFIG_OBJ(log, logging::LogConfig);
  CONFIG_OBJ(monitor, monitor::Monitor::Config);
  CONFIG_ITEM(extra_args, std::vector<String>());
#endif
  // Minimum dirty page share of the mount's BDI, written to sysfs once after mounting (see FuseBdi.h).
  // 0 keeps the kernel default.
  CONFIG_ITEM(bdi_min_dirty_bytes, 16_MB);
  // Mount-wide FUSE_POLL dispatch; changing this requires a remount.
  CONFIG_ITEM(enable_fuse_poll, false);
  // Accept usrbio registrations that name memfd memory and a doorbell pipe by
  // file descriptor instead of /dev/shm paths. Startup-only: a config update
  // cannot change it, so the daemon keeps the protocol it started with.
  // Libraries read the switch from 3fs-virt/iovs/features once per process and
  // mount, and use /dev/shm paths while it is off.
  CONFIG_ITEM(iov_fd_register, false);
  // A usrbio ring names the file and the buffer of an IO by id, so the kernel checks neither.
  // The daemon fails the IOs on a file the ring's user does not hold open in a mode that
  // allows them, or on a buffer another user registered; with this clear it only counts and
  // logs them.
  CONFIG_HOT_UPDATED_ITEM(usrbio_enforce_access, true);
  // Check whether the kernel interrupted a request when polling for cancellation.
  CONFIG_HOT_UPDATED_ITEM(enable_interrupt, false);
  CONFIG_HOT_UPDATED_ITEM(attr_timeout, (double)30);
  CONFIG_HOT_UPDATED_ITEM(entry_timeout, (double)30);
  CONFIG_HOT_UPDATED_ITEM(negative_timeout, (double)5);
  CONFIG_HOT_UPDATED_ITEM(symlink_timeout, (double)5);
  CONFIG_HOT_UPDATED_ITEM(readonly, false);
  CONFIG_HOT_UPDATED_ITEM(memset_before_read, false);
  CONFIG_HOT_UPDATED_ITEM(enable_read_cache, true);
  // Read holes as zeros instead of a short read the kernel takes as EOF: page cache fills are
  // replied in full, direct reads up to the length this mount can prove. The state they consult is maintained
  // regardless of this switch, so it is safe to toggle at runtime in both directions.
  CONFIG_HOT_UPDATED_ITEM(read_hole_zerofill, false);
  // Reuse local committed-write length hints for fsync, flush and release.
  // HF3FS_IOC_FSYNC never uses these hints, regardless of this switch.
  CONFIG_HOT_UPDATED_ITEM(fsync_length_hint, true);
  // HF3FS_IOC_FSYNC stats the file and queries its length from storage itself, sending it as the hint instead of Meta's
  // full query (a lazy-EOF inode still costs Meta a tail-chunk read); false, or any failure or shorter result, leaves
  // the query to Meta.
  CONFIG_HOT_UPDATED_ITEM(force_fsync_client_length_hint, true);
  // false preserves legacy flush-only fdatasync; true confirms length with Meta DataSync,
  // allowing times to remain pending when no metadata write is otherwise needed.
  CONFIG_HOT_UPDATED_ITEM(fdatasync_update_length, false);
  // Let a file's DataSyncs allow lazy EOF, as HF3FS_IOC_ENABLE_LAZY_EOF does, after this many
  // fdatasyncs in a row confirmed appends that stay in the EOF's chunk. Only DataSyncs carry
  // the permission, so fdatasync_update_length must be on, and Meta's `lazy_eof` decides.
  CONFIG_HOT_UPDATED_ITEM(auto_lazy_eof, true);
  CONFIG_HOT_UPDATED_ITEM(auto_lazy_eof_min_appends, 3u, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(file_keep_cache, false);
  CONFIG_SECT(metadata_observer, {
    CONFIG_ITEM(enable, true);
    CONFIG_ITEM(max_keys_per_shard_bucket, 16384u, ConfigCheckers::checkPositive);
  });
  // libfuse session threads read requests from /dev/fuse and hand them to async_fuse_worker; each keeps a receive
  // buffer of max_write (io_bufs.max_buf_size), so 32 threads hold at most 512 MiB on 16 MiB mounts. At most half of
  // them wait for a write pool buffer at once. max_threads is also capped at half the logical cores.
  // max_idle_threads = -1 never retires an idle thread; any other value retires threads past it as each request
  // finishes, and every new thread clones a /dev/fuse fd and allocates a fresh receive buffer. 0 churns a thread on
  // nearly every request. Startup-only.
  CONFIG_ITEM(max_idle_threads, -1);
  CONFIG_ITEM(max_threads, 32);
  // Each libfuse worker thread reads /dev/fuse through its own cloned fd. With a shared fd, every request read and
  // every reply contend on that fd's request queue lock. Startup-only.
  CONFIG_ITEM(clone_fd, true);
  CONFIG_ITEM(enable_writeback_cache, false);
  CONFIG_ITEM(enable_parallel_dirops, false);
  // Request FUSE_CAP_SPLICE_READ, _MOVE and _WRITE at FUSE_INIT. The daemon handles writes with write rather than
  // write_buf, so libfuse copies every spliced request back out of the pipe, while the kernel allocates an array sized
  // by the pipe (grown to max_write) for each request: splicing only adds cost. Splice write only serves
  // fuse_reply_data, which the daemon does not use. Startup-only.
  CONFIG_ITEM(enable_splice, false);
  // Whether to enable FUSE_CAP_ATOMIC_O_TRUNC (kernel passes O_TRUNC to userspace in
  // FUSE_OPEN/FUSE_CREATE, daemon truncates inside the request). Tri-state:
  //   nullopt / unset  -> keep the libfuse default (enabled)
  //   true             -> force enable
  //   false            -> force disable (kernel strips O_TRUNC from FUSE_OPEN and, after the
  //                       open returns, truncates via FUSE_SETATTR(size=0) carrying the fh)
  CONFIG_ITEM(enable_atomic_o_trunc, std::optional<bool>(std::nullopt));
  // Directory listings: on, a real directory is materialized a page at a time as
  // readdir advances; off, the whole listing is pulled on the first call before
  // the reply, which is what stalled a getdents on a huge directory. Hot
  // updated so both behaviours can be compared against the same cluster.
  // Only affects listings started after the change; a handle already paging a
  // listing keeps its behaviour for the rest of that listing.
  CONFIG_HOT_UPDATED_ITEM(enable_incremental_listdir, true);
  CONFIG_OBJ(client, net::Client::Config);
  CONFIG_OBJ(mgmtd, client::MgmtdClientForClient::Config);
  CONFIG_OBJ(storage, storage::client::StorageClient::Config);
  CONFIG_OBJ(meta, meta::client::MetaClientImpl::Config, [&](auto &cfg) { cfg.set_dynamic_stripe(true); });
  CONFIG_ITEM(remount_prefix, (std::optional<std::string>)std::nullopt);
  CONFIG_ITEM(iov_limit, 1_MB);
  CONFIG_ITEM(io_jobq_size, 1024);
  CONFIG_ITEM(batch_io_coros, 128);
  // Shared pool buffers when io_bufs.shared_pool_size is unset (see sharedPoolSize()).
  CONFIG_ITEM(rdma_buf_pool_size, 1024);
  // Rounding of uncommitted write times in stat replies; committed times keep the meta precision. The
  // kernel's timestamp granularity is 1us.
  CONFIG_ITEM(time_granularity, 1_s);
  CONFIG_HOT_UPDATED_ITEM(migration_layout_timeout, std::optional<Duration>());
  CONFIG_HOT_UPDATED_ITEM(check_rmrf, true);
  // Expire-only dentry invalidation (FUSE_EXPIRE_ONLY, protocol >= 7.38): marks the dentry
  // for re-lookup on next access instead of recursively invalidating the whole subtree.
  // Hot-updatable rollback switch - set to false at runtime to force the old invalidate
  // interface. Requires kernel support, see FuseClients::supportExpireEntry.
  CONFIG_HOT_UPDATED_ITEM(notify_entry_expire, true);
  CONFIG_ITEM(notify_inval_threads, 32);

  CONFIG_ITEM(max_uid, 1_M);

  CONFIG_HOT_UPDATED_ITEM(chunk_size_limit, 0_KB);
  // HF3FS_IOC_PUNCH_HOLE removes chunks in sequential rounds of at most this many chunks, bounding
  // how much of the storage client's write concurrency one punch can occupy. 0 removes all chunks of
  // one punch in a single round.
  CONFIG_HOT_UPDATED_ITEM(punch_hole_batch_chunks, 1024u);

  // usrbio ring priorities are gone: all rings share one job queue drained by batch_io_coros workers.
  // max_readahead is io_bufs.max_readahead; the top-level key was never applied to the kernel.
  CONFIG_DEPRECATED(enable_priority, io_jobq_sizes, io_worker_coros, io_job_deq_timeout, max_readahead);

  CONFIG_OBJ(storage_io, storage::client::IoOptions);

  CONFIG_HOT_UPDATED_ITEM(submit_wait_jitter, 1_ms);
  CONFIG_HOT_UPDATED_ITEM(max_jobs_per_ioring, 32);
  // when a worker picks up a job from a ring with io_depth 0, also fold in sqes that
  // arrived in the same ring since the job was claimed, up to this many ios per job;
  // amortizes per-job overhead under load without delaying ios. 0 disables.
  CONFIG_HOT_UPDATED_ITEM(io_job_extend_cap, 0);
  // if > 0, also stop extending a job once it covers this many bytes
  CONFIG_HOT_UPDATED_ITEM(io_job_extend_max_bytes, 0_B);
  // if > 0, watchers claim at most this many outstanding (claimed but unfinished) jobs
  // per io_depth-0 ring; further sqes accumulate in the ring and are drained in bulk by
  // the worker completion path, or folded into a job at dequeue by io_job_extend_cap
  CONFIG_HOT_UPDATED_ITEM(io_ring_max_outstanding_jobs, 0);
  // if > 0, while a ring already has outstanding jobs, watchers only claim once at least
  // this many sqes accumulated; idle rings are always claimed immediately, so lightly
  // loaded rings keep baseline latency while loaded rings form decent batches
  CONFIG_HOT_UPDATED_ITEM(io_ring_min_claim_ios, 0);
  // if > 0, while at least this many jobs are waiting for io workers, sqes of an io_depth-0 ring
  // that already has a waiting job are not claimed separately but folded into that job when a
  // worker starts it (up to io_job_extend_cap). Idle workers never build such a backlog, so this
  // only merges jobs when they are saturated and never limits the concurrency of a ring.
  CONFIG_HOT_UPDATED_ITEM(io_job_merge_min_backlog, 0);
  // if > 0, io watchers busy-poll the rings for this many microseconds after the
  // last time they found jobs, instead of blocking on the submit semaphore
  CONFIG_HOT_UPDATED_ITEM(io_watch_spin_us, 0);

  CONFIG_SECT(io_bufs, {
    CONFIG_ITEM(max_buf_size, 1_MB);
    // The kernel's readahead (FUSE max_readahead), capped at max_buf_size. Negotiated at FUSE_INIT: startup-only.
    CONFIG_ITEM(max_readahead, 1_MB);
    // Startup-only: reads and writes skip the buffer mutex when this is zero.
    CONFIG_ITEM(write_buf_size, 1_MB);
    // Number of registered max_buf_size buffers in the shared pool, which reads, direct and virtual-file writes below
    // write_pool_threshold, and blob put staging draw from; large write payloads use the dedicated write pool.
    // Overrides rdma_buf_pool_size when set. Startup-only.
    CONFIG_ITEM(shared_pool_size, std::optional<uint32_t>(std::nullopt), [](const std::optional<uint32_t> &size) {
      return !size || *size > 0;
    });
    // Number of registered max_buf_size buffers in the write pool, which large write payloads are copied into; a large
    // write waits for one when all are in use, unless write_pool_wait_when_full is off. Startup-only.
    CONFIG_ITEM(write_pool_size, 64u, ConfigCheckers::checkPositive);
    // Writes of at least this size copy their payload into a write pool buffer; smaller ones are heap copies. Smaller
    // writes need more of them in flight than the pool has buffers to keep the network busy, and their heap copies
    // stay cheap; from 2 MiB, the default 64 buffers suffice. Above max_buf_size (as on 1 MiB mounts), no write uses
    // the pool. Must exceed 128 KiB: a pooled write holds a whole max_buf_size buffer, so a tiny threshold wastes the
    // pool and caps small writes at write_pool_size in flight.
    CONFIG_HOT_UPDATED_ITEM(write_pool_threshold, 2_MB, [](Size v) { return v > 128_KB; });
    // When every write pool buffer is in use, a large write waits on the libfuse thread for one, unless half of the
    // libfuse threads are already waiting: those it leaves to reads and metadata requests. When off, or past that
    // limit, it copies the payload to the heap instead, as it also does if a new buffer cannot be registered; the
    // direct and virtual write paths then copy it again into a shared pool buffer. Multi-MiB heap copies each touch
    // fresh pages, which with many concurrent writers costs far more than waiting for a buffer.
    CONFIG_HOT_UPDATED_ITEM(write_pool_wait_when_full, true);
  });

  CONFIG_HOT_UPDATED_ITEM(flush_on_stat, true);
  CONFIG_HOT_UPDATED_ITEM(sync_on_stat, true);
  // only effective with sync_on_stat: serve getattr/lookup by merging locally tracked dirty
  // attributes (write hint length, mtime) into the stat result instead of issuing a meta sync
  // (an FDB write); atime stays server-authoritative and is updated through the read collector. Falls back to a real
  // meta sync when the local state can't prove the file length (e.g. an uncertain write/truncate, or a stale hint
  // beyond the server length).
  CONFIG_HOT_UPDATED_ITEM(merge_on_stat, true);
  CONFIG_HOT_UPDATED_ITEM(dryrun_bench_mode, false);
  CONFIG_HOT_UPDATED_ITEM(enable_renameat2, false);
  // Allow mknod(2) of FIFOs and Unix domain sockets (including bind() to a path). Each client
  // host's kernel serves them locally, so they only connect processes of one host and mount.
  // Only takes effect on default_permissions mounts (allow_other adds it), since the kernel
  // opens them without the daemon's permission check; other mounts never expose them.
  // Enable only after every meta server supports the mknod RPC. Meta hides these inodes from
  // older clients, so only those names fail for them.
  CONFIG_HOT_UPDATED_ITEM(enable_special_files, false);

  struct PeriodSync : public ConfigBase<PeriodSync> {
    CONFIG_HOT_UPDATED_ITEM(enable, true);
    CONFIG_HOT_UPDATED_ITEM(interval, 30_s);
    CONFIG_HOT_UPDATED_ITEM(limit, 1000u);
    CONFIG_HOT_UPDATED_ITEM(flush_write_buf, true);
    CONFIG_OBJ(worker, CoroutinesPoolBase::Config, [](auto &cfg) { cfg.set_coroutines_num(4); });
  };
  CONFIG_OBJ(periodic_sync, PeriodSync);

  CONFIG_SECT(read_sessions, {
    // Track new ordinary opens, read or write, while enabled; enabling does not backfill existing handles.
    // Disabling stops reports, while existing pins remain until their handles close.
    CONFIG_HOT_UPDATED_ITEM(enable, false);
    // Each round waits 0.7-1.3x this interval, at most 2min, so mounts started together spread out.
    CONFIG_HOT_UPDATED_ITEM(report_interval, 1_min, [](Duration interval) {
      return interval > 0_s && interval <= 2_min;
    });
    // Files closed within this age of opening are never reported. Ordinary GC first
    // checks a deleted file after normal_gc_min_delay, which exceeds the read-session
    // TTL, so a reader is still reported well before that: within this age plus one
    // jittered interval and its retries.
    CONFIG_HOT_UPDATED_ITEM(min_open_age, 30_s, [](Duration age) { return age >= 0_s && age <= 1_min; });
  });

  // Some workloads write millions of small files in known formats. Creating and removing a Meta
  // write session per file accounts for much of their metadata cost. Use suffixes to select formats
  // for which the workload guarantees that two clients never write the same file concurrently.
  // Writable opens of a regular file whose name ends with one of `suffixes` skip the Meta
  // write session (Meta's allow_sessionless_write_open must be on). The name is the one last
  // seen by LOOKUP, CREATE, MKNOD, LINK, RENAME or READDIRPLUS while enabled. Such a writer is
  // invisible to GC, unless read_sessions reports it, to session pruning after a crash and to
  // the writer credential.
  CONFIG_SECT(sessionless_write, {
    CONFIG_HOT_UPDATED_ITEM(enable, false);
    CONFIG_HOT_UPDATED_ITEM(suffixes, (std::vector<std::string>{".json", ".jsonl", ".pkl", ".pickle"}));
    // Send the zero UUID on truncate to claim sole writing for a selected file.
    CONFIG_HOT_UPDATED_ITEM(trust_length, true);
  });

  // Shared read sampling interval is min(threshold, 10min); reporting also requires the collector to be enabled.
  CONFIG_HOT_UPDATED_ITEM(relatime_threshold, 86400_s);

  // blob directory support. Commits stage
  // the head chunk through one lease from the shared buffer pool; a head chunk
  // larger than io_bufs.max_buf_size is written in buffer-sized pieces, so the
  // buffer size does not limit the blob dir chunkSize.
  struct BlobDir : public ConfigBase<BlobDir> {
    // fuse-side gate over content dispatch and the CREATE_BLOB_DIR ioctl (the
    // meta side has its own enable_blob_dir; deploy order: every meta server
    // upgraded first). Off = blob dirs browse as empty normal directories.
    CONFIG_HOT_UPDATED_ITEM(enable, false);
    // Snapshot at open/create. One durable receipt per physically published put,
    // retained until directory GC, fences retries after lost commit responses.
    CONFIG_HOT_UPDATED_ITEM(enable_commit_marker, false);
    // Snapshotted by each read open. Off first tries the cached generation and
    // refreshes/retries once on ESTALE; on validates before pinning the first read.
    CONFIG_HOT_UPDATED_ITEM(revalidate_on_first_read, false);
    // Compatibility at the FUSE read reply boundary; internal recovery still uses
    // StaleVersion. Hot updates also affect reads on already-open handles.
    CONFIG_HOT_UPDATED_ITEM(estale_as_enoent, false);
    // put session age cap, counted on CLOCK_BOOTTIME from the first
    // write: a correctness parameter tied to the scrub set-diff's stale-uuid
    // TTL - do not raise casually
    CONFIG_HOT_UPDATED_ITEM(max_put_duration, 3_h);
    // directory liveness: the freshness cap of a directory's confirmation
    // window. No background scan exists - open/create/commit(-point) re-stat
    // the directory synchronously when its last confirmation is older than
    // this, and the kernel's own lookup/getattr traffic keeps the window warm
    // for free (FuseClients::ensureBlobDirAlive / BlobDirTable::confirmDir).
    // A correctness parameter - meta's blob_dir_gc_delay must stay >= ~5x.
    CONFIG_HOT_UPDATED_ITEM(revalidate_interval, 1_min);
    // true: utimes/chmod/chown on blob entries succeed silently WITHOUT
    // persisting anything (the next lookup still shows synthesized attrs) -
    // what cp -p / tar -x need; false: EPERM
    CONFIG_HOT_UPDATED_ITEM(noop_setattr, true);
    // Per-chain removal cap for single-blob cleanup.
    CONFIG_HOT_UPDATED_ITEM(remove_chunks_batch_size, 4u, ConfigCheckers::checkPositive);
    // Per-chain listing page size.
    CONFIG_HOT_UPDATED_ITEM(list_batch_size, 1024u, ConfigCheckers::checkPositive);
    // reply timeouts of committed entries (nullopt = the global attr_timeout/
    // entry_timeout): the cross-mount delete/replace visibility bound; create
    // replies and provisional getattrs pin 0 regardless. There is no
    // negative_timeout - blob content lookups never seed negative dentries.
    CONFIG_HOT_UPDATED_ITEM(entry_timeout, std::optional<double>(std::nullopt));
    CONFIG_HOT_UPDATED_ITEM(attr_timeout, std::optional<double>(std::nullopt));
  };
  CONFIG_OBJ(blob_dir, BlobDir);

  // Shard both async workers and the client BG pool used by USRBIO; preserve each pool's total threads.
  // Requires restart. Older clients only shard async workers.
  CONFIG_ITEM(async_fuse_executor_shards, 1u, ConfigCheckers::checkPositive);
  CONFIG_OBJ(async_fuse_worker, DynamicCoroutinesPool::Config, [](auto &cfg) {
    cfg.set_threads_num(32);
    cfg.set_coroutines_num(256);
  });

 public:
  // The shared pool's buffer count: io_bufs.shared_pool_size, else the older rdma_buf_pool_size.
  size_t sharedPoolSize() const { return io_bufs().shared_pool_size().value_or(rdma_buf_pool_size()); }

  Result<Void> overallValidate() const override {
    if (async_fuse_executor_shards() > async_fuse_worker().threads_num()) {
      return makeError(StatusCode::kConfigValidateFailed,
                       "async_fuse_worker.threads_num must be at least async_fuse_executor_shards");
    }
    const auto &tp = client().thread_pool();
    auto valid = CPUExecutorGroup::validateShardCount(tp.num_bg_threads(),
                                                      tp.bg_thread_pool_stratetry(),
                                                      async_fuse_executor_shards());
    if (!valid) {
      return makeError(
          StatusCode::kConfigValidateFailed,
          fmt::format("async_fuse_executor_shards is incompatible with client.thread_pool: {}", valid.error()));
    }
    return Void{};
  }
};
}  // namespace hf3fs::fuse
