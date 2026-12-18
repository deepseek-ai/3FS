#[path = "support/histogram.rs"]
#[allow(dead_code)] // Only the stress example merges histograms.
mod histogram;

use chunk_engine::*;
use clap::Parser;
use derse::Deserialize;
use histogram::Histogram;
use std::{
    collections::{BTreeMap, BTreeSet, HashMap},
    io::{self, Write},
    path::PathBuf,
    sync::Arc,
    time::{Duration, Instant},
};

/// Print a scan progress line every this many chunk metadata records.
const PROGRESS_INTERVAL: u64 = 1_000_000;
const SECONDS_PER_DAY: u64 = 86_400;
const WRITE_AGE_PERCENTILES: [u64; 12] = [10, 20, 30, 40, 50, 60, 70, 80, 90, 95, 99, 100];

/// Chunk statistics accumulated during the metadata scan.
#[derive(Default)]
struct ChunkStats {
    /// Total metadata records visited.
    scanned: u64,
    /// Inline chunks (no on-disk position, no trailing extents).
    inline: u64,
    /// Non-inline chunks whose `additional_positions` is empty (legacy
    /// contiguous single-extent chunks).
    empty_additional_positions: u64,
    /// Non-inline chunks with one or more trailing physical extents.
    fragmented: u64,
    /// Time elapsed since the last write to each non-inline chunk.
    write_ages: Histogram,
}

impl ChunkStats {
    fn record(&mut self, meta: &ChunkMeta, now: u64) {
        self.scanned += 1;
        if meta.is_inline() {
            self.inline += 1;
            return;
        }

        self.write_ages.record(now.saturating_sub(meta.timestamp));
        if meta.additional_positions.is_empty() {
            self.empty_additional_positions += 1;
        } else {
            self.fragmented += 1;
        }
    }

    /// One-line progress report, e.g. every 1M records.
    fn progress_line(&self, secs: f64) -> String {
        format!(
            "[progress] scanned={} inline={} non_inline_empty_additional_positions={} non_inline_fragmented={} rate={:.0}/s",
            self.scanned,
            self.inline,
            self.empty_additional_positions,
            self.fragmented,
            self.scanned as f64 / secs.max(0.001),
        )
    }

    fn summary_line(&self, secs: f64) -> String {
        let non_inline = self.empty_additional_positions + self.fragmented;
        let pct = if non_inline == 0 {
            0.0
        } else {
            self.empty_additional_positions as f64 * 100.0 / non_inline as f64
        };
        format!(
            "scanned {} chunks in {:.1}s: inline={}, non_inline={}, \
             empty additional_positions={} ({pct:.2}% of non-inline), fragmented={}",
            self.scanned,
            secs,
            self.inline,
            non_inline,
            self.empty_additional_positions,
            self.fragmented,
        )
    }
}

/// Viewer for chunk metadata.
#[derive(Parser, Debug, Clone)]
#[command(version, about, long_about = None)]
pub struct Args {
    /// Path to rocksdb.
    pub path: PathBuf,

    /// Fixed namespace prefix length of the database.
    #[arg(long, default_value_t = 4)]
    pub prefix_len: usize,

    /// Print only write-age percentiles and maximum, skipping allocation diagnostics.
    #[arg(long)]
    pub write_time_distribution: bool,
}

fn scan_chunk_metadata(
    meta_store: &MetaStore,
    now: u64,
    mut inspect: impl FnMut(&[u8], &ChunkMeta) -> Result<()>,
) -> Result<(ChunkStats, Duration)> {
    let mut stats = ChunkStats::default();
    let started = Instant::now();
    meta_store
        .iterator()
        .iterate(MetaKey::chunk_meta_key_prefix(), |key, value| {
            let meta = ChunkMeta::deserialize(value)
                .map_err(|e| Error::deserialize_err("ChunkMeta", "chunk_viewer", value, e))?;
            inspect(key, &meta)?;
            stats.record(&meta, now);
            if stats.scanned.is_multiple_of(PROGRESS_INTERVAL) {
                eprintln!("{}", stats.progress_line(started.elapsed().as_secs_f64()));
            }
            Ok(())
        })?;
    Ok((stats, started.elapsed()))
}

fn format_age(micros: u64) -> String {
    let duration = Duration::from_micros(micros);
    let seconds = duration.as_secs();
    format!(
        "{}d {:02}:{:02}:{:02}.{:06}",
        seconds / SECONDS_PER_DAY,
        seconds / 3_600 % 24,
        seconds / 60 % 60,
        seconds % 60,
        duration.subsec_micros(),
    )
}

fn print_write_time_distribution(ages: &Histogram, mut output: impl Write) -> io::Result<()> {
    for percentile in WRITE_AGE_PERCENTILES {
        let (label, approximation) = if percentile == 100 {
            ("Max".to_owned(), "")
        } else {
            (format!("P{percentile}"), "~")
        };
        let age = ages.percentile(percentile).map_or_else(
            || "N/A".to_owned(),
            |micros| format!("{approximation}{}", format_age(micros)),
        );
        writeln!(output, "{label:<4} {age}")?;
    }
    Ok(())
}

/// All size classes to inspect: the 11 standard power-of-two sizes plus every
/// size (e.g. exact 4 KiB-aligned classes) that has group bitmap records.
/// Group bit keys are ordered by their leading 32-bit chunk size, so seek past
/// each discovered size instead of visiting every group.
fn size_classes(meta_store: &MetaStore) -> Result<BTreeSet<Size>> {
    let mut sizes = BTreeSet::new();
    let mut chunk_size = CHUNK_SIZE_SMALL;
    while chunk_size <= CHUNK_SIZE_ULTRA {
        sizes.insert(chunk_size);
        chunk_size *= 2;
    }

    let mut it = meta_store.iterator();
    it.seek(MetaKey::group_bits_key_prefix())?;
    while it.valid() {
        let key = it.key().unwrap();
        if key.first() != Some(&MetaKey::GROUP_BITS_KEY_PERFIX) {
            break;
        }
        let size = MetaKey::parse_group_bits_key(key)?.chunk_size();
        sizes.insert(size);
        let next = Size::new(size.0 + 1);
        if next.0 >> 32 != 0 {
            break;
        }
        it.seek(MetaKey::group_bits_chunk_size_prefix(GroupId::new(
            next, 0, 0,
        )))?;
    }
    it.status()?;
    Ok(sizes)
}

fn main() -> Result<()> {
    view(Args::parse(), io::stdout().lock())
}

fn view(args: Args, mut output: impl Write) -> Result<()> {
    let write_error = |error: io::Error| Error::IoError(format!("write viewer output: {error}"));

    let meta_config = MetaStoreConfig {
        rocksdb: RocksDBConfig {
            path: args.path,
            create: false,
            read_only: true,
            use_direct_io_for_wal: false,
            use_direct_reads: false,
            max_background_jobs: 8,
            block_cache_size: 0,
            stats_level: StatsLevel::default(),
        },
        prefix_len: args.prefix_len,
    };
    // Inspect legacy V0..V3 databases in place: never upgrade from the viewer.
    let meta_store = MetaStore::open_for_inspection(&meta_config)?;
    if args.write_time_distribution {
        let (stats, _) = scan_chunk_metadata(&meta_store, ChunkMeta::now(), |_, _| Ok(()))?;
        return print_write_time_distribution(&stats.write_ages, output).map_err(write_error);
    }

    let version = meta_store.get_version()?;
    let v3_keys = MetaStore::uses_v3_chunk_id_keys(version);
    writeln!(
        output,
        "version: {version} (chunk id key codec: {})",
        if v3_keys { "V3" } else { "V6" }
    )
    .map_err(write_error)?;

    let mut chunk_allocators = HashMap::new();
    let mut used_map = BTreeMap::new();
    let mut reversed_map = BTreeMap::new();
    let mut group_count = BTreeMap::new();
    let mut real_map = BTreeMap::new();
    for chunk_size in size_classes(&meta_store)? {
        let counter = Arc::new(AllocatorCounter::new(chunk_size));
        let it = meta_store.iterator();
        let chunk_allocator = ChunkAllocator::load(it, counter.clone(), chunk_size)?;
        let allocated_chunks = counter.allocated_chunks();
        let reserved_chunks = counter.reserved_chunks();
        used_map.insert(chunk_size, allocated_chunks - reserved_chunks);
        reversed_map.insert(chunk_size, reserved_chunks);
        group_count.insert(
            chunk_size,
            (
                chunk_allocator.full_groups.len(),
                chunk_allocator.active_groups.len(),
            ),
        );
        real_map.insert(chunk_size, 0u64);
        chunk_allocators.insert(chunk_size, chunk_allocator);
    }

    let mut first_inline_chunk = false;
    let mut first_normal_chunk = false;
    let (stats, elapsed) =
        scan_chunk_metadata(&meta_store, ChunkMeta::now(), |key, chunk_meta| {
            if chunk_meta.is_inline() {
                if !first_inline_chunk {
                    writeln!(output, "first inline chunk_meta: {chunk_meta:#?}")
                        .map_err(write_error)?;
                    first_inline_chunk = true;
                }
            } else {
                if !first_normal_chunk {
                    writeln!(output, "first normal chunk_meta: {chunk_meta:#?}")
                        .map_err(write_error)?;
                    first_normal_chunk = true;
                }
                let chunk_id = if v3_keys {
                    MetaKey::parse_v3_chunk_meta_key(key)
                } else {
                    MetaKey::parse_chunk_meta_key(key, meta_config.prefix_len)
                };
                chunk_meta.validate_positions()?;
                for pos in chunk_meta.positions() {
                    let chunk_size = pos.chunk_size();
                    let allocator = chunk_allocators.get_mut(&chunk_size).ok_or_else(|| {
                        Error::InvalidArg(format!(
                            "chunk {} references size class {chunk_size} without group bits",
                            hex::encode(&chunk_id)
                        ))
                    })?;
                    allocator.reference(
                        pos,
                        ChunkOwner::from_chunk_id(&chunk_id),
                        ReferenceKind::Persisted,
                    )?;
                    real_map.entry(chunk_size).and_modify(|v| *v += 1);
                }
            }
            Ok(())
        })?;
    writeln!(output, "{}", stats.summary_line(elapsed.as_secs_f64())).map_err(write_error)?;
    writeln!(output, "{used_map:#?}").map_err(write_error)?;
    writeln!(output, "{reversed_map:#?}").map_err(write_error)?;
    writeln!(output, "{group_count:#?}").map_err(write_error)?;
    assert_eq!(used_map, real_map);
    print_write_time_distribution(&stats.write_ages, output).map_err(write_error)
}

#[cfg(test)]
mod tests {
    use super::*;
    use derse::Serialize;

    #[test]
    fn write_time_distribution_counts_committed_disk_chunks_once() {
        let dir = tempfile::tempdir().unwrap();
        let mut config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            prefix_len: 0,
        };
        let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
        db.put(MetaKey::version_key(), [MetaStore::LATEST_VERSION], false)
            .unwrap();
        db.put(
            MetaKey::used_size_prefix_len_key(),
            0_u32.to_le_bytes(),
            false,
        )
        .unwrap();

        let day = SECONDS_PER_DAY * 1_000_000;
        let now = 3 * day;
        let group = GroupId::new(CHUNK_SIZE_SMALL, 0, 0);
        let mut group_state = GroupState::empty();
        for index in 0..4 {
            assert_eq!(group_state.allocate(), Some(index));
        }
        db.put(
            MetaKey::group_bits_key(group),
            group_state.as_bytes(),
            false,
        )
        .unwrap();
        let disk = ChunkMeta {
            timestamp: day,
            pos: Position::new(group, 0),
            ..Default::default()
        };
        let fragmented = ChunkMeta {
            timestamp: now + 1,
            pos: Position::new(group, 1),
            additional_positions: vec![Position::new(group, 2)].into(),
            ..disk.clone()
        };
        let recent = ChunkMeta {
            timestamp: now - 1,
            pos: Position::new(group, 3),
            ..disk.clone()
        };
        let inline = ChunkMeta {
            timestamp: 0,
            pos: Position::null(),
            ..disk.clone()
        };
        for (id, meta) in [
            (&b""[..], disk),
            (&b"fragmented"[..], fragmented),
            (&b"recent"[..], recent),
            (&b"inline"[..], inline),
        ] {
            let value: derse::DownwardBytes = meta.serialize().unwrap();
            db.put(
                MetaKey::chunk_meta_key(id, config.prefix_len),
                value.as_slice(),
                false,
            )
            .unwrap();
        }
        db.put(MetaKey::writing_chunk_key(b"pending"), [], true)
            .unwrap();
        drop(db);

        config.rocksdb.create = false;
        config.rocksdb.read_only = true;
        let store = MetaStore::open_for_inspection(&config).unwrap();
        let (stats, _) = scan_chunk_metadata(&store, now, |_, _| Ok(())).unwrap();
        let mut output = Vec::new();
        print_write_time_distribution(&stats.write_ages, &mut output).unwrap();
        assert_eq!(
            String::from_utf8(output).unwrap(),
            concat!(
                "P10  ~0d 00:00:00.000000\n",
                "P20  ~0d 00:00:00.000000\n",
                "P30  ~0d 00:00:00.000000\n",
                "P40  ~0d 00:00:00.000001\n",
                "P50  ~0d 00:00:00.000001\n",
                "P60  ~0d 00:00:00.000001\n",
                "P70  ~2d 00:00:00.000000\n",
                "P80  ~2d 00:00:00.000000\n",
                "P90  ~2d 00:00:00.000000\n",
                "P95  ~2d 00:00:00.000000\n",
                "P99  ~2d 00:00:00.000000\n",
                "Max  2d 00:00:00.000000\n",
            ),
        );

        let args = Args::parse_from([
            "chunk_viewer",
            dir.path().to_str().unwrap(),
            "--prefix-len",
            "0",
        ]);
        let mut output = Vec::new();
        view(args.clone(), &mut output).unwrap();
        let output = String::from_utf8(output).unwrap();
        assert!(output.contains("scanned 4 chunks"));
        assert!(output.contains("non_inline=3"));
        assert!(output.contains("\nP10  ~"));
        assert!(output.contains("\nP99  ~"));
        assert!(output.contains("\nMax  "));
        assert!(!output.contains("N/A"));

        let mut output = Vec::new();
        view(
            Args {
                write_time_distribution: true,
                ..args
            },
            &mut output,
        )
        .unwrap();
        let output = String::from_utf8(output).unwrap();
        assert!(output.starts_with("P10  ~"));
        assert_eq!(output.lines().count(), WRITE_AGE_PERCENTILES.len());
    }
}
