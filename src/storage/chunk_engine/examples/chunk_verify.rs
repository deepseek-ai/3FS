//! Offline CRC32C verifier for chunk engine data.
//!
//! For each given engine root, this tool:
//!   1. Opens the RocksDB (`<root>/meta`) in **read-only** mode (never through
//!      `Engine::open`, which performs WAL replay / version upgrade writes).
//!   2. Scans all chunk metadata to count verifiable chunks.
//!   3. Streams the metadata again through a bounded queue to a pool of worker
//!      threads which read the chunk data from disk (O_DIRECT when supported,
//!      files opened read-only) and compare the CRC32C against the recorded
//!      `ChunkMeta::checksum` (and optionally the per-64KiB fragment checksums).
//!
//! Multiple engines (typically on different disks) are verified in parallel.
//! Memory usage is bounded by `queue_depth × engines` metadata entries plus one
//! reusable aligned buffer per worker thread.
//!
//! Inline chunks are skipped by design; uncommitted chunks are skipped since
//! their on-disk data may be partially written.
//! Metadata versions 0–3, 6 and 7 are supported.

#[cfg(test)]
#[path = "../tests/common/mod.rs"]
mod test_nofile_limit;

use chunk_engine::*;
use clap::Parser;
use dashmap::DashMap;
use derse::Deserialize;
use std::{
    fs::{File, OpenOptions},
    io::Write as _,
    os::unix::fs::{FileExt, OpenOptionsExt},
    path::{Path, PathBuf},
    sync::{
        atomic::{AtomicBool, AtomicU64, Ordering::Relaxed},
        mpsc, Arc, Mutex,
    },
    time::{Duration, Instant},
};

/// Verify CRC32C checksums of all on-disk chunks of one or more chunk engines.
#[derive(Parser, Debug)]
#[command(version, about, long_about = None)]
struct Args {
    /// Paths to chunk engine roots (each contains a `meta` subdirectory and
    /// per-size data directories such as `64KiB/`, `512KiB/`, ...).
    #[arg(required = true)]
    paths: Vec<PathBuf>,

    /// Number of verification threads per engine.
    #[arg(long, default_value_t = 16)]
    threads: usize,

    /// Max number of pending chunk metas queued per engine (bounds memory).
    #[arg(long, default_value_t = 1024)]
    queue_depth: usize,

    /// Disable O_DIRECT reads (use the page cache instead).
    #[arg(long)]
    no_direct_io: bool,

    /// Also verify per-64KiB fragment checksums when present.
    #[arg(long)]
    verify_fragments: bool,

    /// Max number of error lines printed per engine (0 = unlimited).
    #[arg(long, default_value_t = 100)]
    max_error_print: u64,
}

/// Minimal per-chunk info passed from the scanner to the verify workers.
struct Task {
    chunk_id: Bytes,
    positions: Vec<Position>,
    len: u32,
    checksum: u32,
    fragment_checksums: FragmentChecksums,
}

#[derive(Clone, Copy)]
enum KeySchema {
    Legacy,
    V6 { prefix_len: usize },
}

impl KeySchema {
    fn detect(db: &RocksDB) -> Result<Self> {
        let version = match db.get(MetaKey::version_key())? {
            Some(value) if !value.is_empty() => value[0],
            _ => 0,
        };
        if MetaStore::uses_v3_chunk_id_keys(version) {
            Ok(Self::Legacy)
        } else if (MetaStore::V6_MIXED_CHUNK_ID_KEYS..=MetaStore::LATEST_VERSION).contains(&version)
        {
            let prefix_len = match db.get(MetaKey::used_size_prefix_len_key())? {
                Some(value) if value.len() == 4 => {
                    u32::from_le_bytes(value.as_ref().try_into().unwrap()) as usize
                }
                _ => {
                    return Err(Error::MetaError(
                        "V6 database has no valid prefix_len".into(),
                    ))
                }
            };
            Ok(Self::V6 { prefix_len })
        } else {
            Err(Error::MetaError(format!(
                "unsupported database version {version}"
            )))
        }
    }

    fn parse_chunk_meta_key(self, key: &[u8]) -> Bytes {
        match self {
            Self::Legacy => MetaKey::parse_v3_chunk_meta_key(key),
            Self::V6 { prefix_len } => MetaKey::parse_chunk_meta_key(key, prefix_len),
        }
    }
}

#[derive(Default)]
struct EngineStats {
    // Filled by the counting phase.
    total_chunks: AtomicU64,
    total_bytes: AtomicU64,
    inline_chunks: AtomicU64,
    uncommitted_chunks: AtomicU64,
    // Filled by the verification phase.
    done_chunks: AtomicU64,
    done_bytes: AtomicU64,
    ok_chunks: AtomicU64,
    checksum_mismatches: AtomicU64,
    fragment_mismatches: AtomicU64,
    io_errors: AtomicU64,
    meta_errors: AtomicU64,
    printed_errors: AtomicU64,
}

impl EngineStats {
    fn error_count(&self) -> u64 {
        self.checksum_mismatches.load(Relaxed)
            + self.fragment_mismatches.load(Relaxed)
            + self.io_errors.load(Relaxed)
            + self.meta_errors.load(Relaxed)
    }
}

/// Serializes error lines with the progress bar (clears the bar line first).
struct Printer(Mutex<()>);

impl Printer {
    fn error(&self, stats: &EngineStats, max_print: u64, msg: String) {
        let printed = stats.printed_errors.fetch_add(1, Relaxed);
        if max_print > 0 && printed >= max_print {
            return;
        }
        let _guard = self.0.lock().unwrap();
        eprintln!("\r\x1b[2K{msg}");
        if max_print > 0 && printed + 1 == max_print {
            eprintln!("(error output limit reached, further errors suppressed)");
        }
    }
}

fn open_meta_db(root: &Path) -> Result<RocksDB> {
    RocksDB::open::<MetaMergeOp>(&RocksDBConfig {
        path: root.join("meta"),
        create: false,
        read_only: true,
        ..Default::default()
    })
}

/// Phase 1: count verifiable chunks and bytes of one engine.
fn count_engine(root: &Path, stats: &EngineStats) -> Result<()> {
    let db = open_meta_db(root)?;
    KeySchema::detect(&db)?;
    let mut it = db.new_iterator();
    it.iterate(MetaKey::chunk_meta_key_prefix(), |_key, value| {
        match ChunkMeta::deserialize(value) {
            Ok(meta) => {
                if meta.is_inline() {
                    stats.inline_chunks.fetch_add(1, Relaxed);
                } else if meta.uncommitted {
                    stats.uncommitted_chunks.fetch_add(1, Relaxed);
                } else {
                    stats.total_chunks.fetch_add(1, Relaxed);
                    stats.total_bytes.fetch_add(meta.len as u64, Relaxed);
                }
            }
            Err(_) => {
                // Reported during the verification phase.
            }
        }
        Ok(())
    })?;
    Ok(())
}

/// Get (or open) the read-only fd of the cluster file containing `pos`.
fn get_file(
    root: &Path,
    files: &DashMap<(u64, u8), Arc<File>>,
    pos: Position,
    direct_io: bool,
) -> std::io::Result<Arc<File>> {
    let key = (pos.chunk_size().0, pos.cluster());
    if let Some(file) = files.get(&key) {
        return Ok(file.clone());
    }
    let path = root
        .join(pos.chunk_size().to_string())
        .join(format!("{:02X}", pos.cluster()));
    let mut options = OpenOptions::new();
    options.read(true);
    if direct_io {
        options.custom_flags(libc::O_DIRECT);
    }
    let file = Arc::new(options.open(&path)?);
    files.insert(key, file.clone());
    Ok(file)
}

#[allow(clippy::too_many_arguments)]
fn verify_task(
    root: &Path,
    task: &Task,
    buf: &mut AlignedBuffer,
    files: &DashMap<(u64, u8), Arc<File>>,
    direct_io: bool,
    stats: &EngineStats,
    printer: &Printer,
    max_error_print: u64,
) {
    let chunk_id = || hex::encode(task.chunk_id.as_slice());
    let len = task.len as usize;

    if len == 0 {
        if task.checksum == 0 {
            stats.ok_chunks.fetch_add(1, Relaxed);
        } else {
            stats.checksum_mismatches.fetch_add(1, Relaxed);
            printer.error(
                stats,
                max_error_print,
                format!(
                    "[{}] chunk {} len=0 but checksum={:#010x}",
                    root.display(),
                    chunk_id(),
                    task.checksum
                ),
            );
        }
        return;
    }

    let chunk_size: u64 = task.positions.iter().map(|pos| pos.chunk_size().0).sum();
    if len as u64 > chunk_size {
        stats.meta_errors.fetch_add(1, Relaxed);
        printer.error(
            stats,
            max_error_print,
            format!(
                "[{}] chunk {} len {} exceeds chunk size {} at pos {:?}",
                root.display(),
                chunk_id(),
                len,
                chunk_size,
                task.positions
            ),
        );
        return;
    }

    // Read `len` rounded up to 4 KiB so the O_DIRECT alignment requirements
    // hold; the chunk slot on disk is always large enough.
    let aligned_len = len.next_multiple_of(ALIGN_SIZE.0 as usize);
    if buf.len() < aligned_len {
        *buf = AlignedBuffer::new(aligned_len);
    }

    let data = &mut buf[..aligned_len];
    let mut offset = 0;
    for &pos in &task.positions {
        if offset == aligned_len {
            break;
        }
        let count = (aligned_len - offset).min(pos.chunk_size().0 as usize);
        let result = get_file(root, files, pos, direct_io).and_then(|file| {
            file.read_exact_at(&mut data[offset..offset + count], pos.offset().into())
        });
        if let Err(e) = result {
            stats.io_errors.fetch_add(1, Relaxed);
            printer.error(
                stats,
                max_error_print,
                format!(
                    "[{}] chunk {} pread {} bytes at {:?} failed: {e}",
                    root.display(),
                    chunk_id(),
                    count,
                    pos
                ),
            );
            return;
        }
        offset += count;
    }

    let data = &data[..len];
    let actual = crc_fast::crc32_iscsi(data);
    if actual != task.checksum {
        stats.checksum_mismatches.fetch_add(1, Relaxed);
        printer.error(
            stats,
            max_error_print,
            format!(
                "[{}] chunk {} CHECKSUM MISMATCH: expected {:#010x}, actual {:#010x} (len {}, pos {:?})",
                root.display(),
                chunk_id(),
                task.checksum,
                actual,
                len,
                task.positions
            ),
        );
        return;
    }

    // Fragment checksums may be empty for old chunks (backfill pending).
    if !task.fragment_checksums.is_empty() {
        let expected_count = len.div_ceil(FRAGMENT_SIZE);
        if task.fragment_checksums.len() != expected_count {
            stats.fragment_mismatches.fetch_add(1, Relaxed);
            printer.error(
                stats,
                max_error_print,
                format!(
                    "[{}] chunk {} fragment count mismatch: expected {}, recorded {}",
                    root.display(),
                    chunk_id(),
                    expected_count,
                    task.fragment_checksums.len()
                ),
            );
            return;
        }
        for (i, fragment) in data.chunks(FRAGMENT_SIZE).enumerate() {
            let actual = crc_fast::crc32_iscsi(fragment);
            if actual != task.fragment_checksums[i] {
                stats.fragment_mismatches.fetch_add(1, Relaxed);
                printer.error(
                    stats,
                    max_error_print,
                    format!(
                        "[{}] chunk {} FRAGMENT {} MISMATCH: expected {:#010x}, actual {:#010x}",
                        root.display(),
                        chunk_id(),
                        i,
                        task.fragment_checksums[i],
                        actual
                    ),
                );
                return;
            }
        }
    }

    stats.ok_chunks.fetch_add(1, Relaxed);
}

/// Phase 2: verify one engine with one scanner thread + `threads` workers.
fn verify_engine(root: &Path, args: &Args, stats: &EngineStats, printer: &Printer) -> Result<()> {
    let db = open_meta_db(root)?;
    let schema = KeySchema::detect(&db)?;
    let direct_io = !args.no_direct_io && FsType::check(root).support_direct_io();
    let files = DashMap::<(u64, u8), Arc<File>>::new();
    let (tx, rx) = mpsc::sync_channel::<Task>(args.queue_depth);
    let rx = Arc::new(Mutex::new(rx));

    std::thread::scope(|s| -> Result<()> {
        let files = &files;
        let mut workers = Vec::with_capacity(args.threads);
        for _ in 0..args.threads {
            let rx = Arc::clone(&rx);
            workers.push(s.spawn(move || {
                let mut buf = AlignedBuffer::new(CHUNK_SIZE_NORMAL.into());
                loop {
                    // Hold the lock only while waiting in recv().
                    let task = { rx.lock().unwrap().recv() };
                    let Ok(task) = task else { break };
                    let bytes = task.len as u64;
                    verify_task(
                        root,
                        &task,
                        &mut buf,
                        files,
                        direct_io,
                        stats,
                        printer,
                        args.max_error_print,
                    );
                    stats.done_chunks.fetch_add(1, Relaxed);
                    stats.done_bytes.fetch_add(bytes, Relaxed);
                }
            }));
        }

        // Scanner: stream all chunk metas into the bounded queue.
        let mut it = db.new_iterator();
        let scan_result = it.iterate(MetaKey::chunk_meta_key_prefix(), |key, value| {
            let chunk_id = schema.parse_chunk_meta_key(key);
            let meta = match ChunkMeta::deserialize(value) {
                Ok(meta) => meta,
                Err(e) => {
                    stats.meta_errors.fetch_add(1, Relaxed);
                    printer.error(
                        stats,
                        args.max_error_print,
                        format!(
                            "[{}] chunk {} deserialize ChunkMeta failed: {e:?}",
                            root.display(),
                            hex::encode(chunk_id.as_slice())
                        ),
                    );
                    return Ok(());
                }
            };
            if meta.is_inline() || meta.uncommitted {
                return Ok(());
            }
            if let Err(error) = meta.validate_positions() {
                stats.meta_errors.fetch_add(1, Relaxed);
                printer.error(
                    stats,
                    args.max_error_print,
                    format!(
                        "chunk {} invalid positions: {error}",
                        hex::encode(&chunk_id)
                    ),
                );
                return Ok(());
            }
            let task = Task {
                chunk_id,
                positions: meta.positions().collect(),
                len: meta.len,
                checksum: meta.checksum,
                fragment_checksums: if args.verify_fragments {
                    meta.fragment_checksums
                } else {
                    FragmentChecksums::new()
                },
            };
            tx.send(task)
                .map_err(|_| Error::IoError("verify workers exited unexpectedly".to_string()))?;
            Ok(())
        });
        drop(tx); // Let the workers drain the queue and exit.

        for worker in workers {
            worker.join().expect("verify worker panicked");
        }
        scan_result.map(|_| ())
    })
}

fn fmt_bytes(bytes: u64) -> String {
    const UNITS: [&str; 5] = ["B", "KiB", "MiB", "GiB", "TiB"];
    let mut value = bytes as f64;
    let mut unit = 0;
    while value >= 1024.0 && unit + 1 < UNITS.len() {
        value /= 1024.0;
        unit += 1;
    }
    if unit == 0 {
        format!("{bytes}B")
    } else {
        format!("{value:.2}{}", UNITS[unit])
    }
}

fn fmt_duration(secs: u64) -> String {
    format!("{:02}:{:02}:{:02}", secs / 3600, secs / 60 % 60, secs % 60)
}

fn render_progress(
    stats: &[Arc<EngineStats>],
    start: Instant,
    prev_bytes: &mut u64,
    prev_time: &mut Instant,
) {
    let total_chunks: u64 = stats.iter().map(|s| s.total_chunks.load(Relaxed)).sum();
    let total_bytes: u64 = stats.iter().map(|s| s.total_bytes.load(Relaxed)).sum();
    let done_chunks: u64 = stats.iter().map(|s| s.done_chunks.load(Relaxed)).sum();
    let done_bytes: u64 = stats.iter().map(|s| s.done_bytes.load(Relaxed)).sum();
    let errors: u64 = stats.iter().map(|s| s.error_count()).sum();

    let ratio = if total_bytes > 0 {
        done_bytes as f64 / total_bytes as f64
    } else if total_chunks > 0 {
        done_chunks as f64 / total_chunks as f64
    } else {
        1.0
    }
    .clamp(0.0, 1.0);

    const WIDTH: usize = 30;
    let filled = (ratio * WIDTH as f64).round() as usize;
    let bar: String = "=".repeat(filled) + &" ".repeat(WIDTH - filled);

    let now = Instant::now();
    let inst_secs = now.duration_since(*prev_time).as_secs_f64().max(1e-6);
    let inst = (done_bytes.saturating_sub(*prev_bytes)) as f64 / inst_secs;
    *prev_bytes = done_bytes;
    *prev_time = now;

    let elapsed = start.elapsed().as_secs_f64().max(1e-6);
    let avg = done_bytes as f64 / elapsed;
    let eta = if avg > 1.0 && total_bytes > done_bytes {
        fmt_duration(((total_bytes - done_bytes) as f64 / avg) as u64)
    } else {
        "--:--:--".to_string()
    };

    eprint!(
        "\r\x1b[2K[{bar}] {:5.1}%  {done_chunks}/{total_chunks} chunks  {}/{}  cur {}/s  avg {}/s  errors {errors}  ETA {eta}",
        ratio * 100.0,
        fmt_bytes(done_bytes),
        fmt_bytes(total_bytes),
        fmt_bytes(inst as u64),
        fmt_bytes(avg as u64),
    );
    let _ = std::io::stderr().flush();
}

fn main() -> Result<()> {
    let args = Args::parse();
    let stats: Vec<Arc<EngineStats>> = args
        .paths
        .iter()
        .map(|_| Arc::new(EngineStats::default()))
        .collect();
    let printer = Printer(Mutex::new(()));

    // Phase 1: count chunks of all engines in parallel.
    println!("Counting chunks in {} engine(s)...", args.paths.len());
    let count_start = Instant::now();
    std::thread::scope(|s| -> Result<()> {
        let handles: Vec<_> = args
            .paths
            .iter()
            .zip(&stats)
            .map(|(path, stats)| s.spawn(move || count_engine(path, stats)))
            .collect();
        for (handle, path) in handles.into_iter().zip(&args.paths) {
            handle
                .join()
                .expect("count thread panicked")
                .map_err(|e| Error::IoError(format!("count {} failed: {e:?}", path.display())))?;
        }
        Ok(())
    })?;

    let mut grand_chunks = 0u64;
    let mut grand_bytes = 0u64;
    for (path, stats) in args.paths.iter().zip(&stats) {
        let chunks = stats.total_chunks.load(Relaxed);
        let bytes = stats.total_bytes.load(Relaxed);
        grand_chunks += chunks;
        grand_bytes += bytes;
        println!(
            "  {}: {} chunks ({}), skipped: {} inline, {} uncommitted",
            path.display(),
            chunks,
            fmt_bytes(bytes),
            stats.inline_chunks.load(Relaxed),
            stats.uncommitted_chunks.load(Relaxed),
        );
    }
    println!(
        "Total: {} chunks ({}), counted in {:.1}s\n",
        grand_chunks,
        fmt_bytes(grand_bytes),
        count_start.elapsed().as_secs_f64()
    );

    // Phase 2: verify all engines in parallel with a progress reporter.
    let start = Instant::now();
    let stop = AtomicBool::new(false);
    let mut engine_failures = Vec::new();

    std::thread::scope(|s| {
        let reporter = {
            let stats = &stats;
            let stop = &stop;
            s.spawn(move || {
                let mut prev_bytes = 0u64;
                let mut prev_time = Instant::now();
                while !stop.load(Relaxed) {
                    render_progress(stats, start, &mut prev_bytes, &mut prev_time);
                    std::thread::sleep(Duration::from_millis(1000));
                }
                render_progress(stats, start, &mut prev_bytes, &mut prev_time);
                eprintln!();
            })
        };

        let handles: Vec<_> = args
            .paths
            .iter()
            .zip(&stats)
            .map(|(path, stats)| {
                let args = &args;
                let printer = &printer;
                s.spawn(move || verify_engine(path, args, stats, printer))
            })
            .collect();

        for (handle, path) in handles.into_iter().zip(&args.paths) {
            if let Err(e) = handle.join().expect("verify thread panicked") {
                engine_failures.push(format!("{}: {e:?}", path.display()));
            }
        }

        stop.store(true, Relaxed);
        reporter.join().expect("reporter thread panicked");
    });

    // Final summary.
    let elapsed = start.elapsed().as_secs_f64().max(1e-6);
    let mut total_errors = 0u64;
    println!("\nSummary:");
    for (path, stats) in args.paths.iter().zip(&stats) {
        total_errors += stats.error_count();
        println!(
            "  {}: verified {} chunks ({}), ok {}, checksum mismatch {}, fragment mismatch {}, io errors {}, meta errors {}",
            path.display(),
            stats.done_chunks.load(Relaxed),
            fmt_bytes(stats.done_bytes.load(Relaxed)),
            stats.ok_chunks.load(Relaxed),
            stats.checksum_mismatches.load(Relaxed),
            stats.fragment_mismatches.load(Relaxed),
            stats.io_errors.load(Relaxed),
            stats.meta_errors.load(Relaxed),
        );
    }
    let done_bytes: u64 = stats.iter().map(|s| s.done_bytes.load(Relaxed)).sum();
    println!(
        "Elapsed {}, avg throughput {}/s",
        fmt_duration(elapsed as u64),
        fmt_bytes((done_bytes as f64 / elapsed) as u64)
    );

    for failure in &engine_failures {
        eprintln!("ENGINE FAILED: {failure}");
    }

    if total_errors == 0 && engine_failures.is_empty() {
        println!("RESULT: PASS");
        Ok(())
    } else {
        println!("RESULT: FAIL ({total_errors} errors)");
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn offline_verifier_reads_all_extents_and_checks_tail_corruption() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let tail_pos = {
            let engine = Engine::open(&config).unwrap();
            let first = vec![0x17; 64 * 1024];
            let second = vec![0x29; 80 * 1024];
            drop(
                engine
                    .write(b"verify", &first, 0, crc32c::crc32c(&first))
                    .unwrap(),
            );
            let chunk = engine
                .write(
                    b"verify",
                    &second,
                    first.len() as _,
                    crc32c::crc32c(&second),
                )
                .unwrap();
            assert_eq!(chunk.meta().positions().count(), 3);
            chunk.meta().positions().last().unwrap()
        };
        let mut args = Args {
            paths: vec![dir.path().into()],
            threads: 2,
            queue_depth: 1,
            no_direct_io: false,
            verify_fragments: true,
            max_error_print: 10,
        };
        let printer = Printer(Mutex::new(()));
        for normal in [false, true] {
            args.no_direct_io = normal;
            let stats = EngineStats::default();
            count_engine(dir.path(), &stats).unwrap();
            verify_engine(dir.path(), &args, &stats, &printer).unwrap();
            assert_eq!(stats.total_chunks.load(Relaxed), 1);
            assert_eq!(stats.ok_chunks.load(Relaxed), 1);
            assert_eq!(stats.error_count(), 0);
        }

        let path = dir
            .path()
            .join(tail_pos.chunk_size().to_string())
            .join(format!("{:02X}", tail_pos.cluster()));
        let file = OpenOptions::new().write(true).open(path).unwrap();
        file.write_all_at(&[0xff; 4096], tail_pos.offset().0)
            .unwrap();
        drop(file);
        let stats = EngineStats::default();
        verify_engine(dir.path(), &args, &stats, &printer).unwrap();
        assert_eq!(stats.checksum_mismatches.load(Relaxed), 1);
        assert_eq!(stats.ok_chunks.load(Relaxed), 0);
    }
}
