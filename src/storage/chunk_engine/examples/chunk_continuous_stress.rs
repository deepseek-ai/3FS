//! Sustained write/read/GC workload. See docs/continuous-stress.md for usage and metrics.

#[path = "support/continuous_metrics.rs"]
mod metrics;
#[cfg(test)]
#[path = "../tests/common/mod.rs"]
mod test_nofile_limit;
#[path = "support/continuous_workload.rs"]
mod workload;

use anyhow::{bail, ensure, Context, Result};
use chunk_engine::{
    AlignedBuffer, AllocateTask, Allocator, ChunkArc, ChunkOwner, Engine, EngineConfig, GetOption,
    GroupId, Position, RocksDBMetrics, Size, UpdateReq, WritingChunk, CHUNK_SIZE_SMALL,
    CHUNK_SIZE_ULTRA,
};
use clap::Parser;
use metrics::{GcMetrics, ReadMetrics, WriteMetrics};
use rand::Rng;
use std::{
    collections::BTreeMap,
    path::PathBuf,
    sync::{
        atomic::{AtomicU64, Ordering},
        mpsc::{self, Sender},
        Arc, Mutex,
    },
    thread,
    time::{Duration, Instant},
};
use workload::{Snapshot, Workload};

const DATA_LEN: usize = 29 * 1024;
// Read the final partial page too, keeping both address and I/O length aligned.
#[cfg(test)]
const READ_LEN: usize = 32 * 1024;
const PREFIX: &[u8; 4] = b"load";
const MAX_CHUNKS: u64 = 50_000_000;
const FLUSH_INTERVAL: Duration = Duration::from_secs(10);

/// Continuously write, directly read and delete 29KiB chunks until interrupted.
#[derive(Debug, Parser)]
#[command(version, about)]
struct Args {
    /// Fresh engine directory (must be absent or empty).
    path: PathBuf,
    /// Number of synchronous writer threads.
    #[arg(long, default_value_t = 8, value_parser = positive_usize)]
    write_threads: usize,
    /// Number of Direct I/O reader threads; zero disables reads.
    #[arg(long, default_value_t = 4)]
    read_threads: usize,
    /// Update primary access timestamp and increment access_count on read lookup hits.
    #[arg(long)]
    read_update_primary_ts: bool,
    /// Number of GC threads; deletion starts as soon as writes commit.
    #[arg(long, default_value_t = 2, value_parser = positive_usize)]
    gc_threads: usize,
    /// Logical data length of every chunk, in bytes.
    #[arg(long, default_value_t = DATA_LEN, value_parser = positive_usize)]
    chunk_size: usize,
    /// Enable prepare-then-overwrite mode: prepare --max-chunks chunks of
    /// --chunk-size, then randomly overwrite --patch-size bytes of existing
    /// chunks. GC threads are not started in this mode.
    #[arg(long, value_parser = positive_usize)]
    patch_size: Option<usize>,
    /// Byte alignment of the random overwrite offset (used with --patch-size).
    #[arg(long, default_value_t = 1, value_parser = positive_usize)]
    offset_align: usize,
    /// Chunks accumulated independently by each writer/GC thread before submission.
    #[arg(long, default_value_t = 1, value_parser = positive_usize)]
    batch_size: usize,
    /// Commit each batch directly instead of persisting then committing it.
    /// One metadata write per batch instead of two (skips the WAL persist step).
    #[arg(long)]
    commit_only: bool,
    /// Hard limit including in-flight writes and deletes (at most 50 million).
    #[arg(long, default_value_t = MAX_CHUNKS, value_parser = clap::value_parser!(u64).range(1..=MAX_CHUNKS))]
    max_chunks: u64,
    /// Optional time limit, e.g. 30s or 2h. Omit to run until SIGINT/SIGTERM.
    #[arg(long)]
    duration: Option<human_units::Duration>,
    /// Use 32KiB exact slots instead of the default 64KiB standard slots.
    #[arg(long)]
    exact: bool,
    /// Use 64KiB extents for new disk layouts and overwrites when --exact is unset.
    #[arg(long)]
    use_64kib_extents: bool,
    /// Enable Direct I/O for the RocksDB WAL.
    #[arg(long)]
    use_direct_io_for_wal: bool,
    /// Maximum metadata cache entries.
    #[arg(long, default_value_t = 1_000_000, value_parser = positive_usize)]
    meta_cache_max_size: usize,
}

fn positive_usize(value: &str) -> std::result::Result<usize, String> {
    match value.parse::<usize>() {
        Ok(value) if value > 0 => Ok(value),
        _ => Err("must be a positive integer".into()),
    }
}

fn micros(duration: Duration) -> u64 {
    duration.as_micros().min(u64::MAX as u128) as u64
}

// Only the ticket is queued: keeping 32-byte IDs for 50 million chunks would
// unnecessarily multiply the workload's memory overhead. The run salt occupies
// the middle 20 bytes and the monotonic ticket the final 8 bytes.
fn chunk_id(salt: &[u8; 20], ticket: u64) -> [u8; 32] {
    let mut id = [0; 32];
    id[..4].copy_from_slice(PREFIX);
    id[4..24].copy_from_slice(salt);
    id[24..].copy_from_slice(&ticket.to_be_bytes());
    id
}

struct ChunkBatch<T> {
    chunks: Vec<WritingChunk>,
    items: Vec<T>,
}

impl<T> Default for ChunkBatch<T> {
    fn default() -> Self {
        Self {
            chunks: Vec::new(),
            items: Vec::new(),
        }
    }
}

impl<T> ChunkBatch<T> {
    fn is_empty(&self) -> bool {
        self.chunks.is_empty()
    }

    fn push(&mut self, chunk: WritingChunk, item: T) {
        self.chunks.push(chunk);
        self.items.push(item);
    }
}

// Submit one self-contained batch: all chunk updates are already done, then the
// whole batch is persisted (WAL) and committed (metadata) back-to-back. No work
// from another batch is interleaved, so a chunk never waits for a following
// batch before its commit.
fn submit_batch<T>(
    engine: &Engine,
    batch: ChunkBatch<T>,
    commit_only: bool,
) -> Result<(Vec<T>, RocksDBMetrics, RocksDBMetrics, u64, u64)> {
    let ChunkBatch { chunks, items } = batch;
    let mut persist_metrics = RocksDBMetrics::default();
    let mut commit_metrics = RocksDBMetrics::default();
    let persist_begin = Instant::now();
    if commit_only {
        // Single metadata write: commit the batch directly without the WAL
        // persist step. The batch is still self-contained.
        engine.commit_chunks(chunks, true, &mut commit_metrics)?;
        let commit_end = Instant::now();
        return Ok((
            items,
            persist_metrics,
            commit_metrics,
            0,
            micros(commit_end.duration_since(persist_begin)),
        ));
    }
    let refs: Vec<&WritingChunk> = chunks.iter().collect();
    engine.persist_chunks(&refs, true, &mut persist_metrics)?;
    let persist_end = Instant::now();
    drop(refs);
    engine.commit_chunks(chunks, true, &mut commit_metrics)?;
    let commit_end = Instant::now();
    Ok((
        items,
        persist_metrics,
        commit_metrics,
        micros(persist_end.duration_since(persist_begin)),
        micros(commit_end.duration_since(persist_end)),
    ))
}

struct WriteSample {
    ticket: u64,
    start: Instant,
    req: UpdateReq,
    checksum_us: u64,
    update_us: u64,
    update_end: Instant,
}

/// Sum of the staged latencies recorded inside one `UpdateReq`. The engine's
/// update total also contains unstaged work (checksum is measured separately,
/// but cache/lookup/argument and wake-up costs are not individually timed).
fn staged_update_us(req: &UpdateReq) -> u64 {
    let mut sum = 0_u64;
    for (times, latency) in [
        (req.meta_lock_times, req.meta_lock_latency),
        (req.meta_lookup_times, req.meta_lookup_latency),
        (req.allocate_times, req.allocate_latency),
        (req.pread_times, req.pread_latency),
        (req.pwrite_times, req.pwrite_latency),
        (req.copy_on_write_times, req.copy_on_write_latency),
        (req.copy_on_write_read_times, req.copy_on_write_read_latency),
    ] {
        if times > 0 {
            sum = sum.saturating_add(latency);
        }
    }
    sum
}

/// Record one committed batch in `metrics` and return the batch's tickets.
#[allow(clippy::too_many_arguments)]
fn record_committed_batch(
    metrics: &Mutex<WriteMetrics>,
    submit_begin: Instant,
    end: Instant,
    items: Vec<WriteSample>,
    persist_metrics: &RocksDBMetrics,
    commit_metrics: &RocksDBMetrics,
    persist_us: u64,
    commit_us: u64,
    chunks: u64,
    commit_only: bool,
) -> Vec<u64> {
    let submit_us = persist_us.saturating_add(commit_us);
    let mut samples = metrics.lock().unwrap();
    if !commit_only {
        samples.record_batch(persist_metrics, true, false, chunks);
    }
    samples.record_batch(commit_metrics, false, true, chunks);
    let persist_phases = if commit_only {
        0
    } else {
        persist_metrics.persist_prepare_latency
            + persist_metrics.update_latency
            + persist_metrics.persist_finish_latency
    };
    let commit_phases = commit_metrics.commit_prepare_latency
        + commit_metrics.update_latency
        + commit_metrics.commit_finish_latency;
    samples
        .record_submit_out(submit_us.saturating_sub(persist_phases.saturating_add(commit_phases)));
    let mut tickets = Vec::with_capacity(items.len());
    for sample in items {
        let update_out_us = sample
            .update_us
            .saturating_sub(staged_update_us(&sample.req));
        let wait_batch_us = micros(submit_begin.saturating_duration_since(sample.update_end));
        samples.record_phases(
            sample.checksum_us,
            sample.update_us,
            update_out_us,
            wait_batch_us,
            // Commit follows this batch's persist immediately; there is no
            // cross-batch pipeline gap.
            0,
            submit_us,
        );
        samples.record_write(micros(end.duration_since(sample.start)), &sample.req);
        tickets.push(sample.ticket);
    }
    tickets
}

fn write_loop(
    engine: &Engine,
    workload: &Workload,
    metrics: &Mutex<WriteMetrics>,
    salt: &[u8; 20],
    chunk_size: usize,
    exact: bool,
    use_64kib_extents: bool,
    batch_size: usize,
    commit_only: bool,
) -> Result<()> {
    let mut data = AlignedBuffer::new(chunk_size);
    rand::rng().fill_bytes(&mut data);
    assert_eq!(data.as_ptr() as usize % 4096, 0);
    let mut current = ChunkBatch::default();
    loop {
        // Never block on capacity while holding a batch that GC cannot yet see.
        let ticket = if current.is_empty() {
            workload.reserve()?
        } else {
            workload.try_reserve()?
        };
        if let Some(ticket) = ticket {
            let id = chunk_id(salt, ticket);
            data[..8].copy_from_slice(&ticket.to_le_bytes());
            // Include time accumulating this thread's batch through commit;
            // waiting for quota before starting this chunk is excluded.
            let start = Instant::now();
            let checksum_begin = Instant::now();
            let checksum = crc_fast::crc32_iscsi(&data[..chunk_size]);
            let checksum_us = micros(checksum_begin.elapsed());
            let mut req = UpdateReq {
                data: data.as_ptr() as u64,
                length: chunk_size as u32,
                checksum,
                fail_if_exists: true,
                exact_chunk_size: exact,
                use_64kib_extents,
                ..Default::default()
            };
            let update_begin = Instant::now();
            let chunk = engine.update_chunk(&id, &mut req)?;
            let update_end = Instant::now();
            let update_us = micros(update_end.duration_since(update_begin));
            current.push(
                chunk,
                WriteSample {
                    ticket,
                    start,
                    req,
                    checksum_us,
                    update_us,
                    update_end,
                },
            );
            if current.chunks.len() < batch_size {
                continue;
            }
        } else if current.is_empty() {
            break;
        }

        let chunks = current.chunks.len() as u64;
        let submit_begin = Instant::now();
        let (items, persist_metrics, commit_metrics, persist_us, commit_us) =
            submit_batch(engine, current, commit_only)?;
        let end = Instant::now();
        current = ChunkBatch::default();
        let tickets = record_committed_batch(
            metrics,
            submit_begin,
            end,
            items,
            &persist_metrics,
            &commit_metrics,
            persist_us,
            commit_us,
            chunks,
            commit_only,
        );
        // Readers and GC can only see chunks whose commit has succeeded.
        workload.publish_batch(&tickets);
    }
    Ok(())
}

/// Random partial overwrite of chunks created by `prepare_chunks`.
///
/// Every writer owns a disjoint shard of the prepared chunk IDs and walks it in
/// order, so a chunk never receives a second update before its batch commits.
#[allow(clippy::too_many_arguments)]
fn overwrite_loop(
    engine: &Engine,
    workload: &Workload,
    metrics: &Mutex<WriteMetrics>,
    salt: &[u8; 20],
    shard_start: u64,
    shard_len: u64,
    chunk_size: usize,
    patch_size: usize,
    offset_align: usize,
    exact: bool,
    use_64kib_extents: bool,
    batch_size: usize,
    commit_only: bool,
) -> Result<()> {
    assert!(shard_len > 0, "overwrite shards must not be empty");
    assert!(chunk_size >= patch_size);
    let mut patch = AlignedBuffer::new(patch_size);
    rand::rng().fill_bytes(&mut patch);
    let mut rng = rand::rng();
    // Offsets stay inside the logical chunk and are multiples of offset_align.
    let max_offset = chunk_size - patch_size;
    let offset_slots = max_offset / offset_align + 1;
    let batch_len = batch_size.min(shard_len as usize);
    let mut current = ChunkBatch::default();
    let mut cursor = rng.next_u64();
    let mut counter = 0_u64;
    loop {
        if !workload.is_stopped() {
            let ticket = shard_start + cursor % shard_len;
            cursor = cursor.wrapping_add(1);
            patch[..8].copy_from_slice(&counter.to_le_bytes());
            counter = counter.wrapping_add(1);
            let offset = (rng.next_u64() as usize % offset_slots) * offset_align;
            // Include time accumulating this thread's batch through commit;
            // waiting for shutdown before starting this chunk is excluded.
            let start = Instant::now();
            let checksum_begin = Instant::now();
            let checksum = crc_fast::crc32_iscsi(&patch[..patch_size]);
            let checksum_us = micros(checksum_begin.elapsed());
            let mut req = UpdateReq {
                data: patch.as_ptr() as u64,
                length: patch_size as u32,
                offset: offset as u32,
                checksum,
                exact_chunk_size: exact,
                use_64kib_extents,
                ..Default::default()
            };
            let update_begin = Instant::now();
            let chunk = engine.update_chunk(&chunk_id(salt, ticket), &mut req)?;
            let update_end = Instant::now();
            let update_us = micros(update_end.duration_since(update_begin));
            current.push(
                chunk,
                WriteSample {
                    ticket,
                    start,
                    req,
                    checksum_us,
                    update_us,
                    update_end,
                },
            );
            if current.chunks.len() < batch_len {
                continue;
            }
        } else if current.is_empty() {
            break;
        }

        let chunks = current.chunks.len() as u64;
        let submit_begin = Instant::now();
        let (items, persist_metrics, commit_metrics, persist_us, commit_us) =
            submit_batch(engine, current, commit_only)?;
        let end = Instant::now();
        current = ChunkBatch::default();
        let _ = record_committed_batch(
            metrics,
            submit_begin,
            end,
            items,
            &persist_metrics,
            &commit_metrics,
            persist_us,
            commit_us,
            chunks,
            commit_only,
        );
        workload.record_overwrites(chunks);
    }
    Ok(())
}

/// Create `count` full chunks and publish them for readers (overwrite mode prep).
fn prepare_chunks(
    engine: &Engine,
    workload: &Workload,
    salt: &[u8; 20],
    chunk_size: usize,
    exact: bool,
    use_64kib_extents: bool,
    count: u64,
) -> Result<()> {
    let mut data = AlignedBuffer::new(chunk_size);
    rand::rng().fill_bytes(&mut data);
    let mut tickets = Vec::with_capacity(count as usize);
    for _ in 0..count {
        // Reserve quota so the prepared chunks show up as outstanding and live.
        let ticket = workload
            .reserve()?
            .ok_or_else(|| anyhow::anyhow!("workload stopped while preparing chunks"))?;
        data[..8].copy_from_slice(&ticket.to_le_bytes());
        let mut req = UpdateReq {
            data: data.as_ptr() as u64,
            length: chunk_size as u32,
            checksum: crc_fast::crc32_iscsi(&data[..chunk_size]),
            fail_if_exists: true,
            exact_chunk_size: exact,
            use_64kib_extents,
            ..Default::default()
        };
        engine.update(&chunk_id(salt, ticket), &mut req)?;
        tickets.push(ticket);
    }
    workload.publish_batch(&tickets);
    Ok(())
}

fn gc_loop(
    engine: &Engine,
    workload: &Workload,
    metrics: &Mutex<GcMetrics>,
    salt: &[u8; 20],
    batch_size: usize,
    commit_only: bool,
) -> Result<()> {
    let mut current = ChunkBatch::default();
    loop {
        // Flush locally held deletes before waiting for more work, so writers
        // cannot get stuck waiting for capacity owned by a partial GC batch.
        let ticket = if current.is_empty() {
            workload.take()
        } else {
            workload.try_take()
        };
        if let Some(ticket) = ticket {
            let chunk = engine.update_chunk(
                &chunk_id(salt, ticket),
                &mut UpdateReq {
                    is_remove: true,
                    ..Default::default()
                },
            )?;
            current.push(chunk, ());
            if current.chunks.len() < batch_size {
                continue;
            }
        } else if current.is_empty() {
            break;
        }
        let chunks = current.chunks.len() as u64;
        let (_items, persist_metrics, commit_metrics, _persist_us, _commit_us) =
            submit_batch(engine, current, commit_only)?;
        current = ChunkBatch::default();
        let mut samples = metrics.lock().unwrap();
        if !commit_only {
            samples.record_batch(&persist_metrics, true, false, chunks);
        }
        samples.record_batch(&commit_metrics, false, true, chunks);
        drop(samples);
        // The API has committed deletion and released its WritingChunk refs.
        workload.deleted_batch(chunks as usize);
    }
    Ok(())
}

fn check_direct_reads(allocator: &Allocator) -> Result<()> {
    for cluster in 0..=u8::MAX {
        let pos = Position::new(GroupId::new(allocator.clusters.chunk_size, cluster, 0), 0);
        let fd = allocator.clusters.fd_and_offset(pos).direct_fd;
        // SAFETY: The descriptor is borrowed from the live allocator. F_GETFL
        // only reads its flags; it neither changes them nor takes ownership.
        let flags = unsafe { libc::fcntl(fd, libc::F_GETFL) };
        if flags < 0 {
            return Err(std::io::Error::last_os_error()).context("check read descriptor flags");
        }
        ensure!(flags & libc::O_DIRECT != 0,
            "Direct I/O reads are unavailable for {} (cluster {cluster}); use a filesystem supporting O_DIRECT or --read-threads 0",
            allocator.clusters.path.display());
    }
    Ok(())
}

fn get_read_chunk(engine: &Engine, id: &[u8], update_primary_ts: bool) -> Result<Option<ChunkArc>> {
    if !update_primary_ts {
        return Ok(engine.get(id)?);
    }
    let mut chunks = BTreeMap::from([(
        id,
        (
            GetOption {
                update_primary_ts: true,
                ..Default::default()
            },
            None,
        ),
    )]);
    // Use the engine's timestamp/access-count update path and only committed data.
    // This submits metadata changes to the existing background writer.
    engine.batch_get(&mut chunks, false)?;
    let (_, (_, chunk)) = chunks.pop_first().unwrap();
    Ok(chunk)
}

fn read_loop(
    engine: &Engine,
    workload: &Workload,
    metrics: &Mutex<ReadMetrics>,
    salt: &[u8; 20],
    update_primary_ts: bool,
    chunk_size: usize,
    read_len: usize,
    verify_ticket: bool,
) -> Result<()> {
    let mut data = AlignedBuffer::new(read_len);
    data.fill(0);
    assert_eq!(data.as_ptr() as usize % 4096, 0);
    let mut rng = rand::rng();
    while let Some(ticket) = workload.sample_for_read(rng.next_u64()) {
        let id = chunk_id(salt, ticket);
        let begin = Instant::now();
        let Some(chunk) = get_read_chunk(engine, &id, update_primary_ts)? else {
            // GC won the race between sampling and acquiring the chunk reference.
            metrics.lock().unwrap().record_miss();
            continue;
        };
        ensure!(
            chunk.meta().len as usize == chunk_size && chunk.capacity() as usize >= read_len,
            "unexpected length/capacity for read ticket {ticket}"
        );
        // The Arc pins the physical slot even if GC removes the ID while reading.
        // Passing the full aligned buffer is essential: an unaligned length would
        // select normal_fd instead of Direct I/O.
        let io_begin = Instant::now();
        chunk.pread(&mut data, 0, false)?;
        let pread_us = micros(io_begin.elapsed());
        let total_us = micros(begin.elapsed());
        let checksum = crc_fast::crc32_iscsi(&data[..chunk_size]);
        ensure!(
            checksum == chunk.meta().checksum,
            "read checksum mismatch for ticket {ticket}: expected {:08x}, got {checksum:08x}",
            chunk.meta().checksum
        );
        if verify_ticket {
            ensure!(
                data[..8] == ticket.to_le_bytes(),
                "read ticket mismatch for {ticket}"
            );
        }
        drop(chunk);
        metrics.lock().unwrap().record(total_us, pread_us);
    }
    Ok(())
}

fn allocate_loop(
    engine: &Engine,
    allocators: &[Arc<Allocator>],
    workload: &Workload,
) -> Result<()> {
    while !workload.wait(Duration::from_millis(100)) {
        for allocator in allocators {
            allocator.do_allocate_task(4, 8, &engine.meta_store)?;
        }
    }
    Ok(())
}

fn flush_loop(engine: &Engine, workload: &Workload, flushes: &AtomicU64) -> Result<()> {
    let mut next_flush = Instant::now() + FLUSH_INTERVAL;
    while !workload.wait(next_flush.saturating_duration_since(Instant::now())) {
        engine.sync_and_clear_dirty_chunks()?;
        flushes.fetch_add(1, Ordering::Relaxed);
        next_flush += FLUSH_INTERVAL;
        // Skip missed ticks if syncing itself takes over ten seconds.
        if next_flush <= Instant::now() {
            next_flush = Instant::now() + FLUSH_INTERVAL;
        }
    }
    Ok(())
}

struct StopOnDrop(Arc<Workload>);

impl Drop for StopOnDrop {
    fn drop(&mut self) {
        self.0.stop();
    }
}

fn spawn_worker<'scope>(
    scope: &'scope thread::Scope<'scope, '_>,
    name: String,
    workload: &Arc<Workload>,
    errors: &Sender<anyhow::Error>,
    run: impl FnOnce() -> Result<()> + Send + 'scope,
) -> Result<()> {
    let workload = workload.clone();
    let errors = errors.clone();
    thread::Builder::new()
        .name(name.clone())
        .spawn_scoped(scope, move || {
            let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(run))
                .unwrap_or_else(|panic| {
                    let message = panic
                        .downcast_ref::<String>()
                        .map(String::as_str)
                        .or_else(|| panic.downcast_ref::<&str>().copied())
                        .unwrap_or("unknown panic");
                    Err(anyhow::anyhow!("worker panicked: {message}"))
                });
            if let Err(error) = result {
                let _ = errors.send(error.context(name));
                workload.stop();
            }
        })
        .context("spawn worker")?;
    Ok(())
}

struct Reporter {
    start: Instant,
    previous_time: Instant,
    previous_written: u64,
    previous_deleted: u64,
    previous_overwrites: u64,
    /// Bytes per reported write operation: chunk size when creating chunks,
    /// patch size when overwriting existing chunks.
    data_len: usize,
    read_len: usize,
    overwrite_mode: bool,
    reads: u64,
    read_misses: u64,
    table: ReportTable,
}

#[derive(Default)]
struct ReportTable {
    columns: Vec<(&'static str, usize)>,
    displayed_columns: Vec<&'static str>,
    next_header_at: Duration,
}

impl ReportTable {
    fn print(&mut self, elapsed: Duration, cells: &[(&'static str, String)]) {
        print!("{}", self.render(elapsed, cells));
    }

    fn render(&mut self, elapsed: Duration, cells: &[(&'static str, String)]) -> String {
        let mut output = String::new();
        let columns: Vec<_> = cells
            .iter()
            .map(|(name, value)| {
                let previous_width = self
                    .columns
                    .iter()
                    .find(|(previous, _)| previous == name)
                    .map_or(0, |(_, width)| *width);
                // Pad only as needed to align headings and observed values.
                (*name, previous_width.max(name.len()).max(value.len()))
            })
            .collect();
        // Column growth must not trigger extra headers. Measure from the last
        // actual header so delayed reports cannot produce catch-up bursts.
        if elapsed >= self.next_header_at {
            // New stages become visible together with their next timed header.
            // Keep tracking them in `columns` so transient stages are not lost.
            self.displayed_columns = columns.iter().map(|(name, _)| *name).collect();
            output.push_str("# Latency (us): p50/p90/p99/max; - = no samples\n");
            let header = columns
                .iter()
                .map(|(name, width)| format!("{name:>width$}"))
                .collect::<Vec<_>>()
                .join(" | ");
            output.push_str(&header);
            output.push('\n');
            output.push_str(
                &columns
                    .iter()
                    .map(|(_, width)| "-".repeat(*width))
                    .collect::<Vec<_>>()
                    .join("-+-"),
            );
            output.push('\n');
            self.next_header_at = elapsed.saturating_add(Duration::from_secs(10));
        }
        self.columns = columns;
        output.push_str(
            &cells
                .iter()
                .zip(&self.columns)
                .filter(|((name, _), _)| self.displayed_columns.contains(name))
                .map(|((_, value), (_, width))| format!("{value:>width$}"))
                .collect::<Vec<_>>()
                .join(" | "),
        );
        output.push('\n');
        output
    }
}

impl Reporter {
    fn new(data_len: usize, read_len: usize, overwrite_mode: bool) -> Self {
        let start = Instant::now();
        Self {
            start,
            previous_time: start,
            previous_written: 0,
            previous_deleted: 0,
            previous_overwrites: 0,
            data_len,
            read_len,
            overwrite_mode,
            reads: 0,
            read_misses: 0,
            table: ReportTable::default(),
        }
    }

    fn print(
        &mut self,
        snapshot: Snapshot,
        metrics: &[Mutex<WriteMetrics>],
        gc_metrics: &Mutex<GcMetrics>,
        read_metrics: &[Mutex<ReadMetrics>],
        allocator: &Allocator,
        flushes: u64,
        final_report: bool,
    ) {
        let now = Instant::now();
        let seconds = now
            .duration_since(self.previous_time)
            .as_secs_f64()
            .max(1e-9);
        let writes = if self.overwrite_mode {
            snapshot.overwrites - self.previous_overwrites
        } else {
            snapshot.written - self.previous_written
        };
        let deletes = snapshot.deleted - self.previous_deleted;
        let used = allocator.counter.used_size();
        let mut interval = WriteMetrics::default();
        for shard in metrics {
            // Allocate and merge outside the writer's lock.
            let replacement = WriteMetrics::default();
            let samples = std::mem::replace(&mut *shard.lock().unwrap(), replacement);
            interval.merge(&samples);
        }
        let gc_interval = std::mem::replace(&mut *gc_metrics.lock().unwrap(), GcMetrics::default());
        let mut read_interval = ReadMetrics::default();
        for shard in read_metrics {
            let replacement = ReadMetrics::default();
            let samples = std::mem::replace(&mut *shard.lock().unwrap(), replacement);
            read_interval.merge(&samples);
        }
        self.reads += read_interval.count();
        self.read_misses += read_interval.misses();
        let elapsed = now.duration_since(self.start);
        let mut cells = vec![
            (
                "kind",
                if final_report { "FINAL" } else { "STATS" }.to_owned(),
            ),
            ("t(s)", format!("{:.1}", elapsed.as_secs_f64())),
            ("write/s", format!("{:.0}", writes as f64 / seconds)),
            (
                "MiB/s",
                format!(
                    "{:.1}",
                    writes as f64 * self.data_len as f64 / seconds / (1 << 20) as f64
                ),
            ),
            ("gc/s", format!("{:.0}", deletes as f64 / seconds)),
            ("live", (snapshot.written - snapshot.deleted).to_string()),
            ("outstanding", snapshot.outstanding.to_string()),
            ("peak", snapshot.peak_outstanding.to_string()),
            ("free_groups", used.empty_groups.to_string()),
            ("flushes", flushes.to_string()),
            ("n", interval.count().to_string()),
        ];
        if !read_metrics.is_empty() {
            cells.extend([
                (
                    "read/s",
                    format!("{:.0}", read_interval.count() as f64 / seconds),
                ),
                (
                    "rMiB/s",
                    format!(
                        "{:.1}",
                        read_interval.count() as f64 * self.read_len as f64
                            / seconds
                            / (1 << 20) as f64
                    ),
                ),
                (
                    "rmiss/s",
                    format!("{:.0}", read_interval.misses() as f64 / seconds),
                ),
            ]);
        }
        if self.overwrite_mode {
            cells.push(("overwrites", snapshot.overwrites.to_string()));
        }
        for (name, value) in interval
            .columns()
            .into_iter()
            .chain(gc_interval.columns())
            .chain(read_interval.columns())
        {
            // Keep previously observed stages visible even in empty intervals.
            if value.is_some()
                || self
                    .table
                    .columns
                    .iter()
                    .any(|(previous, _)| *previous == name)
            {
                cells.push((name, value.unwrap_or_else(|| "-".into())));
            }
        }
        self.table.print(elapsed, &cells);
        if final_report {
            println!(
                "written={} deleted={} queued={} overwrites={} reads={} read_misses={}",
                snapshot.written,
                snapshot.deleted,
                snapshot.queued,
                snapshot.overwrites,
                self.reads,
                self.read_misses
            );
        }
        self.previous_time = now;
        self.previous_written = snapshot.written;
        self.previous_deleted = snapshot.deleted;
        self.previous_overwrites = snapshot.overwrites;
    }
}

fn run(args: Args) -> Result<()> {
    if args
        .duration
        .as_ref()
        .is_some_and(|duration| duration.0.is_zero())
    {
        bail!("--duration must be positive; omit it for an unlimited run");
    }
    let chunk_size = args.chunk_size;
    let read_len = chunk_size.next_multiple_of(4096);
    let overwrite_mode = args.patch_size.is_some();
    let patch_size = args.patch_size.unwrap_or(0);
    ensure!(
        chunk_size <= CHUNK_SIZE_ULTRA.0 as usize,
        "--chunk-size must be at most 64 MiB"
    );
    if overwrite_mode {
        ensure!(
            patch_size <= chunk_size,
            "--patch-size must be at most --chunk-size"
        );
        ensure!(
            args.offset_align <= chunk_size,
            "--offset-align must be at most --chunk-size"
        );
        ensure!(
            args.max_chunks >= args.write_threads as u64,
            "--max-chunks must be at least --write-threads in overwrite mode"
        );
        ensure!(
            args.max_chunks.saturating_mul(chunk_size as u64) <= 128 << 30,
            "overwrite mode prepares --max-chunks full chunks; keep --max-chunks * --chunk-size <= 128 GiB"
        );
    }
    // Overwrite mode keeps the prepared chunks alive, so GC is disabled.
    let gc_threads = if overwrite_mode { 0 } else { args.gc_threads };
    // All live chunks must be accounted for by this run's quota and GC queue.
    std::fs::create_dir_all(&args.path).context("create stress directory")?;
    if std::fs::read_dir(&args.path)?.next().transpose()?.is_some() {
        bail!("stress directory must be empty: {}", args.path.display());
    }
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()?;
    let (mut interrupt, mut terminate) = runtime.block_on(async {
        use tokio::signal::unix::{signal, SignalKind};
        Ok::<_, std::io::Error>((
            signal(SignalKind::interrupt())?,
            signal(SignalKind::terminate())?,
        ))
    })?;
    let engine = Arc::new(Engine::open(&EngineConfig {
        path: args.path.clone(),
        create: true,
        prefix_len: PREFIX.len(),
        use_direct_io_for_wal: args.use_direct_io_for_wal,
        max_background_jobs: 16,
        meta_cache_max_size: args.meta_cache_max_size,
        ..Default::default()
    })?);
    // Keep the group pool warm for the size class used by new layouts and overwrites.
    let layout_allocator = if args.exact {
        // Create the lazy exact allocator once before writers race to use it.
        let temporary = engine.allocators.allocate_exact(
            ChunkOwner::from_chunk_id(b"chunk-stress-warmup"),
            Size::new(chunk_size as u64),
            true,
        )?;
        engine.allocators.select_by_pos(temporary.meta().pos)?
    } else if args.use_64kib_extents {
        engine.allocators.select_by_size(CHUNK_SIZE_SMALL)?
    } else {
        engine
            .allocators
            .select_by_size(Size::new(chunk_size as u64))?
    };
    let allocators = vec![layout_allocator.clone()];
    if args.read_threads > 0 {
        check_direct_reads(&layout_allocator)?;
    }
    while !matches!(
        layout_allocator.do_allocate_task(8, 8, &engine.meta_store)?,
        AllocateTask::None
    ) {}
    let mut salt = [0; 20];
    rand::rng().fill_bytes(&mut salt);
    let workload = Arc::new(Workload::new(args.max_chunks));
    let metrics: Vec<_> = (0..args.write_threads)
        .map(|_| Mutex::new(WriteMetrics::default()))
        .collect();
    let read_metrics: Vec<_> = (0..args.read_threads)
        .map(|_| Mutex::new(ReadMetrics::default()))
        .collect();
    let gc_metrics = Mutex::new(GcMetrics::default());
    let flushes = AtomicU64::new(0);
    let (errors_tx, errors_rx) = mpsc::channel();
    if overwrite_mode {
        let prepare_begin = Instant::now();
        prepare_chunks(
            &engine,
            &workload,
            &salt,
            chunk_size,
            args.exact,
            args.use_64kib_extents,
            args.max_chunks,
        )?;
        let prepare_seconds = prepare_begin.elapsed().as_secs_f64().max(1e-9);
        println!(
            "PREPARE chunks={} chunk_size={} patch_size={} offset_align={} seconds={:.3} chunks_per_s={:.0} MiB_per_s={:.1}",
            args.max_chunks,
            chunk_size,
            patch_size,
            args.offset_align,
            prepare_seconds,
            args.max_chunks as f64 / prepare_seconds,
            args.max_chunks as f64 * chunk_size as f64 / prepare_seconds / (1 << 20) as f64,
        );
    }
    // Start the reporting interval after the prepare phase.
    let mut reporter = Reporter::new(
        if overwrite_mode {
            patch_size
        } else {
            chunk_size
        },
        read_len,
        overwrite_mode,
    );
    println!(
        "path={} mode={} writers={} write_sync=true readers={} read_update_primary_ts={} gc={} batch_size={} commit_only={} exact={} use_64kib_extents={} max_chunks={} chunk_size={} patch_size={} offset_align={} read_io_bytes={} id_bytes=32 prefix=load prefix_len=4 buffer_alignment=4096 slot_size={} free_group_target=4..8 allocate_interval=100ms flush_interval=10s stats_interval=1s duration={:?}",
        args.path.display(),
        if overwrite_mode { "overwrite" } else { "create" },
        args.write_threads, args.read_threads, args.read_update_primary_ts, gc_threads, args.batch_size, args.commit_only, args.exact, args.use_64kib_extents, args.max_chunks,
        chunk_size, patch_size, args.offset_align, read_len,
        layout_allocator.clusters.chunk_size, args.duration,
    );
    let outcome = thread::scope(|scope| -> Result<()> {
        // Also stop and wake existing workers if spawning another worker fails.
        let _stop_on_exit = StopOnDrop(workload.clone());
        spawn_worker(
            scope,
            "allocate-groups".into(),
            &workload,
            &errors_tx,
            || allocate_loop(&engine, &allocators, &workload),
        )?;
        spawn_worker(scope, "flush".into(), &workload, &errors_tx, || {
            flush_loop(&engine, &workload, &flushes)
        })?;
        for index in 0..gc_threads {
            spawn_worker(scope, format!("gc-{index}"), &workload, &errors_tx, || {
                gc_loop(
                    &engine,
                    &workload,
                    &gc_metrics,
                    &salt,
                    args.batch_size,
                    args.commit_only,
                )
            })?;
        }
        for (index, shard) in read_metrics.iter().enumerate() {
            let engine = &engine;
            let workload_ref = &workload;
            let salt = &salt;
            let update_primary_ts = args.read_update_primary_ts;
            let verify_ticket = !overwrite_mode;
            spawn_worker(
                scope,
                format!("read-{index}"),
                &workload,
                &errors_tx,
                move || {
                    read_loop(
                        engine,
                        workload_ref,
                        shard,
                        salt,
                        update_primary_ts,
                        chunk_size,
                        read_len,
                        verify_ticket,
                    )
                },
            )?;
        }
        for (index, shard) in metrics.iter().enumerate() {
            let engine = &engine;
            let workload_ref = &workload;
            let salt = &salt;
            let exact = args.exact;
            let use_64kib_extents = args.use_64kib_extents;
            let batch_size = args.batch_size;
            let commit_only = args.commit_only;
            // Overwrite mode gives each writer a disjoint slice of prepared chunks.
            let overwrite_shard = overwrite_mode.then(|| {
                let threads = args.write_threads as u64;
                let base = args.max_chunks / threads;
                let extra = args.max_chunks % threads;
                let index = index as u64;
                let start = index * base + index.min(extra);
                let len = base + u64::from(index < extra);
                (start, len)
            });
            spawn_worker(
                scope,
                format!("write-{index}"),
                &workload,
                &errors_tx,
                move || {
                    if let Some((shard_start, shard_len)) = overwrite_shard {
                        overwrite_loop(
                            engine,
                            workload_ref,
                            shard,
                            salt,
                            shard_start,
                            shard_len,
                            chunk_size,
                            patch_size,
                            args.offset_align,
                            exact,
                            use_64kib_extents,
                            batch_size,
                            commit_only,
                        )
                    } else {
                        write_loop(
                            engine,
                            workload_ref,
                            shard,
                            salt,
                            chunk_size,
                            exact,
                            use_64kib_extents,
                            batch_size,
                            commit_only,
                        )
                    }
                },
            )?;
        }
        runtime.block_on(async {
            let mut ticker = tokio::time::interval(Duration::from_secs(1));
            ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
            ticker.tick().await;
            let deadline = async {
                if let Some(duration) = &args.duration {
                    tokio::time::sleep(duration.0).await;
                } else {
                    std::future::pending::<()>().await;
                }
            };
            tokio::pin!(deadline);
            loop {
                tokio::select! {
                    _ = interrupt.recv() => break,
                    _ = terminate.recv() => break,
                    _ = &mut deadline => break,
                    _ = ticker.tick() => {
                        reporter.print(
                            workload.snapshot(),
                            &metrics,
                            &gc_metrics,
                            &read_metrics,
                            &layout_allocator,
                            flushes.load(Ordering::Relaxed),
                            false,
                        );
                        if workload.is_stopped() { break; }
                    }
                }
            }
        });
        Ok(())
    });
    // Scope exit joins every worker before the final flush and Engine teardown.
    engine.stop_and_join();
    let final_flush = engine.sync_and_clear_dirty_chunks().context("final flush");
    if final_flush.is_ok() {
        flushes.fetch_add(1, Ordering::Relaxed);
    }
    reporter.print(
        workload.snapshot(),
        &metrics,
        &gc_metrics,
        &read_metrics,
        &layout_allocator,
        flushes.load(Ordering::Relaxed),
        true,
    );
    outcome?;
    if let Ok(error) = errors_rx.try_recv() {
        return Err(error);
    }
    final_flush?;
    Ok(())
}

fn main() -> Result<()> {
    run(Args::parse())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn table_width_changes_do_not_repeat_headers() {
        let mut table = ReportTable::default();
        let mut cells = vec![("n", "1".into()), ("write", "1/2/3/4".into())];
        let first = table.render(Duration::from_secs(1), &cells);
        assert_eq!(first.matches("# Latency").count(), 1);
        for second in 2..=10 {
            cells[0].1 = 10_u64.pow(second).to_string();
            cells[1].1 = format!("1/2/3/{}", 10_u64.pow(second));
            let output = table.render(Duration::from_secs(second as u64), &cells);
            assert!(!output.contains("# Latency"), "{output}");
            assert_eq!(output.lines().count(), 1);
            assert!(output.contains(&cells[0].1));
            assert!(output.contains(&cells[1].1));
        }
        assert_eq!(
            table
                .render(Duration::from_secs(11), &cells)
                .matches("# Latency")
                .count(),
            1
        );
    }

    #[test]
    fn table_headers_wait_ten_seconds_even_after_schema_changes_or_delays() {
        let mut table = ReportTable::default();
        let mut cells = vec![("n", "0".into())];
        assert!(table
            .render(Duration::from_millis(1500), &cells)
            .contains("# Latency"));
        cells.push(("write", "1/2/3/4".into()));
        for millis in [2000, 10000, 11499] {
            let output = table.render(Duration::from_millis(millis), &cells);
            assert!(!output.contains("# Latency"));
            assert!(
                !output.contains("1/2/3/4"),
                "do not show an unlabeled column"
            );
        }
        let output = table.render(Duration::from_millis(11500), &cells);
        assert_eq!(output.matches("# Latency").count(), 1);
        assert!(output.lines().nth(1).unwrap().contains("write"));
        let delayed = table.render(Duration::from_millis(39900), &cells);
        assert_eq!(delayed.matches("# Latency").count(), 1);
        for millis in [39901, 40000, 48899] {
            assert!(!table
                .render(Duration::from_millis(millis), &cells)
                .contains("# Latency"));
        }
        assert!(table
            .render(Duration::from_millis(49900), &cells)
            .contains("# Latency"));
    }

    #[test]
    fn ids_have_fixed_prefix_and_unique_full_width_tickets() {
        let salt = [0x5a; 20];
        for ticket in [0, 1, u32::MAX as u64, u64::MAX] {
            let id = chunk_id(&salt, ticket);
            assert_eq!(&id[..4], PREFIX);
            assert_eq!(&id[4..24], &salt);
            assert_eq!(u64::from_be_bytes(id[24..].try_into().unwrap()), ticket);
        }
    }

    #[test]
    fn cli_rejects_disabled_workers_and_invalid_limits() {
        for (option, value) in [
            ("--write-threads", "0"),
            ("--gc-threads", "0"),
            ("--batch-size", "0"),
            ("--patch-size", "0"),
            ("--offset-align", "0"),
            ("--batch-size", "-1"),
            ("--max-chunks", "0"),
            ("--max-chunks", "50000001"),
            ("--meta-cache-max-size", "0"),
        ] {
            assert!(Args::try_parse_from(["stress", "/tmp/stress", option, value]).is_err());
        }
        assert_eq!(
            Args::try_parse_from(["stress", "/tmp/stress"])
                .unwrap()
                .batch_size,
            1
        );
        assert_eq!(
            Args::try_parse_from(["stress", "/tmp/stress", "--batch-size", "32"])
                .unwrap()
                .batch_size,
            32
        );
        assert_eq!(
            Args::try_parse_from(["stress", "/tmp/stress"])
                .unwrap()
                .read_threads,
            4
        );
        assert_eq!(
            Args::try_parse_from(["stress", "/tmp/stress", "--read-threads", "0"])
                .unwrap()
                .read_threads,
            0
        );
        assert!(
            !Args::try_parse_from(["stress", "/tmp/stress"])
                .unwrap()
                .read_update_primary_ts
        );
        assert!(
            Args::try_parse_from(["stress", "/tmp/stress", "--read-update-primary-ts"])
                .unwrap()
                .read_update_primary_ts
        );
        assert!(Args::try_parse_from(["stress", "/tmp/stress"])
            .unwrap()
            .patch_size
            .is_none());
        assert_eq!(
            Args::try_parse_from(["stress", "/tmp/stress", "--patch-size", "13312"])
                .unwrap()
                .patch_size,
            Some(13312)
        );
    }

    #[test]
    fn read_timestamp_flag_updates_only_primary_and_persists_access_count() {
        use chunk_engine::AccessTimestamp;
        let dir = tempfile::tempdir().unwrap();
        let mut config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 4,
            meta_cache_max_size: 16,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();
        let id = chunk_id(&[17; 20], 0);
        let initial_ts = AccessTimestamp::new(1, 2);
        let mut data = AlignedBuffer::new(DATA_LEN);
        data.fill(0x5a);
        let chunk = engine
            .update_chunk(
                &id,
                &mut UpdateReq {
                    data: data.as_ptr() as u64,
                    length: DATA_LEN as u32,
                    checksum: crc_fast::crc32_iscsi(&data[..DATA_LEN]),
                    access_timestamp: initial_ts.as_u64(),
                    ..Default::default()
                },
            )
            .unwrap();
        engine
            .persist_chunks(&[&chunk], false, &mut Default::default())
            .unwrap();
        engine
            .commit_chunks(vec![chunk], false, &mut Default::default())
            .unwrap();

        let initial_access_record = engine.meta_store.get_access_timestamp(&id).unwrap();
        for _ in 0..2 {
            let chunk = get_read_chunk(&engine, &id, false).unwrap().unwrap();
            assert_eq!(chunk.meta().access_timestamp, initial_ts);
            assert_eq!(chunk.meta().access_count, 0);
        }
        assert_eq!(
            engine.meta_store.get_access_timestamp(&id).unwrap(),
            initial_access_record
        );
        let before_read = AccessTimestamp::now_secs();
        let mut updated_ts = initial_ts;
        for count in 1..=2 {
            let chunk = get_read_chunk(&engine, &id, true).unwrap().unwrap();
            updated_ts = chunk.meta().access_timestamp;
            assert!(updated_ts.primary_ts() >= before_read);
            assert_eq!(updated_ts.secondary_ts(), initial_ts.secondary_ts());
            assert_eq!(chunk.meta().access_count, count);
            let unchanged = get_read_chunk(&engine, &id, false).unwrap().unwrap();
            assert_eq!(unchanged.meta().access_timestamp, updated_ts);
            assert_eq!(unchanged.meta().access_count, count);
        }
        let missing = chunk_id(&[17; 20], 1);
        for enabled in [false, true] {
            assert!(get_read_chunk(&engine, &missing, enabled)
                .unwrap()
                .is_none());
        }
        engine.stop_and_join();
        assert_eq!(
            engine.meta_store.get_access_timestamp(&id).unwrap(),
            (updated_ts, 2)
        );
        assert_eq!(
            engine.meta_store.get_access_timestamp(&missing).unwrap(),
            (AccessTimestamp::default(), 0)
        );
        drop(engine);
        config.create = false;
        let reopened = Engine::open(&config).unwrap();
        let chunk = reopened.get(&id).unwrap().unwrap();
        assert_eq!(chunk.meta().access_timestamp, updated_ts);
        assert_eq!(chunk.meta().access_count, 2);
    }

    #[test]
    fn direct_reads_pin_deleted_chunks_until_the_read_finishes() {
        for exact in [false, true] {
            let dir = tempfile::tempdir().unwrap();
            let engine = Engine::open(&EngineConfig {
                path: dir.path().into(),
                create: true,
                prefix_len: 4,
                meta_cache_max_size: 16,
                ..Default::default()
            })
            .unwrap();
            let salt = [25; 20];
            let mut data = AlignedBuffer::new(READ_LEN);
            data.fill(0x5a);
            let mut held = None;
            for ticket in 0_u64..2 {
                data[..8].copy_from_slice(&ticket.to_le_bytes());
                let id = chunk_id(&salt, ticket);
                let chunk = engine
                    .update_chunk(
                        &id,
                        &mut UpdateReq {
                            data: data.as_ptr() as u64,
                            length: DATA_LEN as u32,
                            checksum: crc_fast::crc32_iscsi(&data[..DATA_LEN]),
                            exact_chunk_size: exact,
                            ..Default::default()
                        },
                    )
                    .unwrap();
                engine
                    .persist_chunks(&[&chunk], false, &mut Default::default())
                    .unwrap();
                engine
                    .commit_chunks(vec![chunk], false, &mut Default::default())
                    .unwrap();
                if ticket == 0 {
                    let chunk = engine.get(&id).unwrap().unwrap();
                    let allocator = engine.allocators.select_by_pos(chunk.meta().pos).unwrap();
                    check_direct_reads(&allocator).unwrap();
                    held = Some(chunk);
                    drop(engine.remove(&id).unwrap());
                    assert!(engine.get(&id).unwrap().is_none());
                }
            }
            let held = held.unwrap();
            let replacement = engine.get(&chunk_id(&salt, 1)).unwrap().unwrap();
            assert_ne!(held.meta().pos, replacement.meta().pos);
            let mut actual = AlignedBuffer::new(READ_LEN);
            actual.fill(0xff);
            held.pread(&mut actual, 0, false).unwrap();
            assert_eq!(
                crc_fast::crc32_iscsi(&actual[..DATA_LEN]),
                held.meta().checksum
            );
            assert_eq!(&actual[..8], &0_u64.to_le_bytes());
            assert!(actual[8..DATA_LEN].iter().all(|&byte| byte == 0x5a));
            assert!(actual[DATA_LEN..].iter().all(|&byte| byte == 0));
        }
    }

    #[test]
    fn concurrent_workload_preserves_data_and_reopens_within_limit() {
        for (exact, batch_size, limit) in
            [(false, 1, 3), (true, 8, 3), (false, 16, 1), (true, 4, 128)]
        {
            let dir = tempfile::tempdir().unwrap();
            let mut config = EngineConfig {
                path: dir.path().into(),
                create: true,
                prefix_len: 4,
                meta_cache_max_size: 64,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();
            let allocator = if exact {
                let temporary = engine
                    .allocators
                    .allocate_exact(
                        ChunkOwner::from_chunk_id(b"chunk-stress-warmup"),
                        Size::new(DATA_LEN as u64),
                        true,
                    )
                    .unwrap();
                engine
                    .allocators
                    .select_by_pos(temporary.meta().pos)
                    .unwrap()
            } else {
                engine
                    .allocators
                    .select_by_size(Size::new(DATA_LEN as u64))
                    .unwrap()
            };
            check_direct_reads(&allocator).unwrap();
            let workload = Arc::new(Workload::new(limit));
            let metrics: Vec<_> = (0..4)
                .map(|_| Mutex::new(WriteMetrics::default()))
                .collect();
            let read_metrics: Vec<_> = (0..2).map(|_| Mutex::new(ReadMetrics::default())).collect();
            let gc_metrics = Mutex::new(GcMetrics::default());
            let (errors_tx, errors_rx) = mpsc::channel();
            let salt = [42; 20];
            thread::scope(|scope| {
                let _stop_on_exit = StopOnDrop(workload.clone());
                for (index, metric) in read_metrics.iter().enumerate() {
                    let engine = &engine;
                    let workload_ref = &workload;
                    spawn_worker(
                        scope,
                        format!("test-read-{index}"),
                        &workload,
                        &errors_tx,
                        move || {
                            read_loop(
                                engine,
                                workload_ref,
                                metric,
                                &salt,
                                index % 2 == 0,
                                DATA_LEN,
                                READ_LEN,
                                true,
                            )
                        },
                    )
                    .unwrap();
                }
                for (index, metric) in metrics.iter().enumerate() {
                    let engine = &engine;
                    let workload_ref = &workload;
                    spawn_worker(
                        scope,
                        format!("test-write-{index}"),
                        &workload,
                        &errors_tx,
                        move || {
                            write_loop(
                                engine,
                                workload_ref,
                                metric,
                                &salt,
                                DATA_LEN,
                                exact,
                                false,
                                batch_size,
                                false,
                            )
                        },
                    )
                    .unwrap();
                }
                for index in 0..2 {
                    spawn_worker(
                        scope,
                        format!("test-gc-{index}"),
                        &workload,
                        &errors_tx,
                        || gc_loop(&engine, &workload, &gc_metrics, &salt, batch_size, false),
                    )
                    .unwrap();
                }
                let deadline = Instant::now() + Duration::from_secs(10);
                while !workload.is_stopped()
                    && (workload.snapshot().deleted < 40
                        || read_metrics
                            .iter()
                            .any(|metric| metric.lock().unwrap().count() == 0))
                {
                    assert!(Instant::now() < deadline, "write/read/GC workload stalled");
                    thread::sleep(Duration::from_millis(5));
                }
            });
            if let Ok(error) = errors_rx.try_recv() {
                panic!("worker failed: {error:#}");
            }
            assert!(read_metrics
                .iter()
                .all(|metric| metric.lock().unwrap().count() > 0));
            let snapshot = workload.snapshot();
            assert!(snapshot.deleted >= 40);
            assert!(snapshot.peak_outstanding <= limit);
            assert_eq!(snapshot.outstanding, snapshot.written - snapshot.deleted);
            assert_eq!(snapshot.outstanding, snapshot.queued as u64);
            assert_eq!(
                metrics
                    .iter()
                    .map(|metric| metric.lock().unwrap().count())
                    .sum::<u64>(),
                snapshot.written
            );
            assert!(engine.query_uncommitted_chunks(PREFIX).unwrap().is_empty());
            engine.stop_and_join();
            engine.sync_and_clear_dirty_chunks().unwrap();
            drop(allocator);
            drop(engine);

            config.create = false;
            let engine = Engine::open(&config).unwrap();
            assert!(engine.query_uncommitted_chunks(PREFIX).unwrap().is_empty());
            let chunks = engine.query_all_chunks(PREFIX).unwrap();
            assert_eq!(chunks.len() as u64, snapshot.outstanding);
            for (id, meta) in chunks {
                assert_eq!(id.len(), 32);
                assert_eq!(&id[..4], PREFIX);
                assert_eq!(&id[4..24], &salt);
                assert_eq!(meta.len as usize, DATA_LEN);
                assert_eq!(u64::from(meta.pos.offset()) % 4096, 0);
                assert_eq!(
                    u64::from(meta.pos.chunk_size()),
                    if exact { 32 << 10 } else { 64 << 10 }
                );
                let chunk = engine.get(&id).unwrap().unwrap();
                let mut data = AlignedBuffer::new(chunk.capacity() as usize);
                chunk.pread(&mut data, 0, true).unwrap();
                assert_eq!(crc_fast::crc32_iscsi(&data[..DATA_LEN]), meta.checksum);
                let ticket = u64::from_be_bytes(id[24..].try_into().unwrap());
                assert_eq!(&data[..8], &ticket.to_le_bytes());
                assert!(data[DATA_LEN..].iter().all(|byte| *byte == 0));
            }
        }
    }
    #[test]
    fn overwrite_mode_prepares_chunks_and_validates_random_patches() {
        for use_64kib_extents in [false, true] {
            let dir = tempfile::tempdir().unwrap();
            let engine = Engine::open(&EngineConfig {
                path: dir.path().into(),
                create: true,
                prefix_len: 4,
                meta_cache_max_size: 64,
                ..Default::default()
            })
            .unwrap();
            let chunk_size = 256 * 1024;
            let patch_size = 13 * 1024;
            let limit = 8_u64;
            let salt = [33; 20];
            let workload = Arc::new(Workload::new(limit));
            prepare_chunks(
                &engine,
                &workload,
                &salt,
                chunk_size,
                false,
                use_64kib_extents,
                limit,
            )
            .unwrap();
            assert_eq!(workload.snapshot().written, limit);
            assert_eq!(workload.snapshot().queued, limit as usize);
            let metrics: Vec<_> = (0..2)
                .map(|_| Mutex::new(WriteMetrics::default()))
                .collect();
            let read_metrics = Mutex::new(ReadMetrics::default());
            let (errors_tx, errors_rx) = mpsc::channel();
            thread::scope(|scope| {
                let _stop_on_exit = StopOnDrop(workload.clone());
                spawn_worker(
                    scope,
                    "test-overwrite-read".into(),
                    &workload,
                    &errors_tx,
                    || {
                        read_loop(
                            &engine,
                            &workload,
                            &read_metrics,
                            &salt,
                            false,
                            chunk_size,
                            chunk_size,
                            false,
                        )
                    },
                )
                .unwrap();
                for (index, metric) in metrics.iter().enumerate() {
                    let engine = &engine;
                    let workload_ref = &workload;
                    let salt = &salt;
                    let shard_start = index as u64 * (limit / 2);
                    spawn_worker(
                        scope,
                        format!("test-overwrite-{index}"),
                        &workload,
                        &errors_tx,
                        move || {
                            overwrite_loop(
                                engine,
                                workload_ref,
                                metric,
                                salt,
                                shard_start,
                                limit / 2,
                                chunk_size,
                                patch_size,
                                1,
                                false,
                                use_64kib_extents,
                                4,
                                false,
                            )
                        },
                    )
                    .unwrap();
                }
                let deadline = Instant::now() + Duration::from_secs(10);
                while !workload.is_stopped() && workload.snapshot().overwrites < 200 {
                    assert!(Instant::now() < deadline, "overwrite workload stalled");
                    thread::sleep(Duration::from_millis(5));
                }
                workload.stop();
            });
            if let Ok(error) = errors_rx.try_recv() {
                panic!("worker failed: {error:#}");
            }
            let snapshot = workload.snapshot();
            assert_eq!(snapshot.written, limit);
            assert!(snapshot.overwrites >= 200, "{snapshot:?}");
            assert_eq!(snapshot.outstanding, limit);
            assert!(read_metrics.lock().unwrap().count() > 0);
            // The commit path keeps every prepared chunk consistent with its checksums.
            for ticket in 0..limit {
                let chunk = engine.get(&chunk_id(&salt, ticket)).unwrap().unwrap();
                assert_eq!(chunk.meta().len as usize, chunk_size);
                assert_eq!(
                    chunk.meta().fragment_checksums.len(),
                    chunk_size.div_ceil(chunk_engine::FRAGMENT_SIZE)
                );
                let mut data = AlignedBuffer::new(chunk_size);
                chunk.pread(&mut data, 0, true).unwrap();
                assert_eq!(
                    crc_fast::crc32_iscsi(&data[..chunk_size]),
                    chunk.meta().checksum
                );
            }
            engine.stop_and_join();
            engine.sync_and_clear_dirty_chunks().unwrap();
        }
    }
}
