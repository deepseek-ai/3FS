use chunk_engine::*;
use clap::Parser;
use colored::Colorize;
use comfy_table::presets::UTF8_FULL;
use comfy_table::{Cell, Color, ContentArrangement, Table};
use derse::Deserialize;
use std::{
    collections::{BTreeMap, HashMap, HashSet},
    path::PathBuf,
    time::{Duration, Instant},
};

/// Read-only diagnostics for a chunk_engine meta RocksDB.
///
/// Opens the DB directly in read-only mode (no WAL replay / version upgrade
/// writes), scans key spaces and prints schema info, chunk statistics,
/// per-size-class group / space usage, access & write time stats, recovery
/// queue state (writing / backfill / dirty), and cross-key-space consistency
/// checks. Metadata versions 0–3, 6 and 7 are supported.
#[derive(Parser, Debug, Clone)]
#[command(version, about, long_about = None)]
pub struct Args {
    /// Path to rocksdb.
    pub path: PathBuf,

    /// Max number of chunk ids to print in the sample listing. Other tables
    /// (queues, GC candidates, etc.) always print all entries.
    #[arg(long, default_value_t = 10)]
    pub limit: usize,

    /// Report GC candidates: chunks whose last access (primary_ts) is older
    /// than this many days, or never accessed. 0 disables the report.
    #[arg(long, default_value_t = 0)]
    pub gc_days: u64,

    /// Run the prefix 3 (pos -> chunk) consistency check. Skips by default:
    /// the check needs to build an in-memory pos -> chunk_id map over every
    /// on-disk chunk in pass 1, which costs memory proportional to chunk count.
    #[arg(long, default_value_t = false)]
    pub pos_check: bool,
}

#[derive(Default)]
struct SizeClassStat {
    blocks: u64,
    data_bytes: u64,
}

#[derive(Default)]
struct GroupStat {
    groups: u64,
    full: u64,
    active: u64,
    empty: u64,
    active_slots: u64,
}

#[derive(Clone, Copy)]
enum KeySchema {
    Legacy,
    V6 { prefix_len: usize },
}

impl KeySchema {
    fn from_version(version: u8, prefix_len: usize) -> Result<Self> {
        if MetaStore::uses_v3_chunk_id_keys(version) {
            Ok(Self::Legacy)
        } else if (MetaStore::V6_MIXED_CHUNK_ID_KEYS..=MetaStore::LATEST_VERSION).contains(&version)
        {
            Ok(Self::V6 { prefix_len })
        } else {
            Err(Error::MetaError(format!(
                "unsupported database version {version}"
            )))
        }
    }

    fn parse_chunk_id(self, key: &[u8]) -> Bytes {
        match self {
            Self::Legacy => MetaKey::parse_v3_chunk_meta_key(key),
            Self::V6 { prefix_len } => MetaKey::parse_chunk_meta_key(key, prefix_len),
        }
    }

    fn label(self) -> &'static str {
        match self {
            Self::Legacy => "legacy",
            Self::V6 { .. } => "V6",
        }
    }
}

/// Build an empty UTF-8 table with rounded corners and the given header.
fn new_table(header: Vec<&str>) -> Table {
    let mut table = Table::new();
    table
        .load_style(UTF8_FULL.with_rounded_corners())
        .set_content_arrangement(ContentArrangement::Dynamic);
    table.set_header(header);
    table
}

/// A cell with an optional foreground colour (auto-disabled when not a TTY).
fn cell(v: impl ToString, color: Option<Color>) -> Cell {
    match color {
        Some(color) => Cell::new(v.to_string()).fg(color),
        None => Cell::new(v.to_string()),
    }
}

fn section(title: &str) {
    println!("\n{}", title.bold().cyan());
}

fn ok(s: &str) -> String {
    s.green().bold().to_string()
}

fn warn(s: &str) -> String {
    s.yellow().to_string()
}

fn err(s: &str) -> String {
    s.red().bold().to_string()
}

/// Scan every key starting with `prefix`, tolerating per-entry parse failures.
/// Returns `(entries, failed_entries)`.
fn scan_prefix<F>(rocksdb: &RocksDB, prefix: &[u8], f: F) -> Result<(u64, u64)>
where
    F: FnMut(&[u8], &[u8]) -> Result<()>,
{
    scan_prefix_report(rocksdb, "", prefix, f)
}

/// Like `scan_prefix`, but periodically prints progress to stderr when the
/// scan runs for more than a few seconds (keyspace-wide scans on large
/// databases otherwise look like a hang while they stream through millions of
/// entries).
fn scan_prefix_report<F>(
    rocksdb: &RocksDB,
    label: &str,
    prefix: &[u8],
    mut f: F,
) -> Result<(u64, u64)>
where
    F: FnMut(&[u8], &[u8]) -> Result<()>,
{
    let mut it = rocksdb.new_iterator();
    it.seek(prefix)?;
    let mut count = 0u64;
    let mut errors = 0u64;
    let started = Instant::now();
    let mut next_report = started + Duration::from_secs(5);
    while it.valid() {
        let key = it.key().unwrap();
        if !key.starts_with(prefix.as_ref()) {
            break;
        }
        if count.is_multiple_of(65_536) {
            let now = Instant::now();
            if now >= next_report {
                let secs = now.duration_since(started).as_secs_f64();
                eprintln!(
                    "[scan] {}: {} entries ({:.0} keys/s)",
                    if label.is_empty() {
                        hex::encode(prefix)
                    } else {
                        label.into()
                    },
                    fmt_num(count),
                    count as f64 / secs.max(0.001)
                );
                next_report = now + Duration::from_secs(5);
            }
        }
        match f(key, it.value().unwrap_or(&[])) {
            Ok(()) => count += 1,
            Err(_) => errors += 1,
        }
        it.next();
    }
    it.status()?;
    let secs = started.elapsed().as_secs_f64();
    if secs >= 1.0 {
        eprintln!(
            "[scan] {}: done, {} entries, {} errors ({:.1}s)",
            if label.is_empty() {
                hex::encode(prefix)
            } else {
                label.into()
            },
            fmt_num(count),
            fmt_num(errors),
            secs
        );
    }
    Ok((count, errors))
}

fn fmt_num(n: u64) -> String {
    let s = n.to_string();
    let mut out = String::with_capacity(s.len() + s.len() / 3);
    for (i, ch) in s.chars().enumerate() {
        if i > 0 && (s.len() - i).is_multiple_of(3) {
            out.push(',');
        }
        out.push(ch);
    }
    out
}

fn fmt_secs(secs: i64) -> String {
    if secs <= 0 {
        return "never".into();
    }
    let t = secs as libc::time_t;
    let mut tm: libc::tm = unsafe { std::mem::zeroed() };
    unsafe { libc::gmtime_r(&t, &mut tm) };
    format!(
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC",
        tm.tm_year + 1900,
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec
    )
}

fn fmt_micros(micros: u64) -> String {
    if micros == 0 {
        return "0".into();
    }
    fmt_secs((micros / 1_000_000) as i64)
}

fn deserialize_meta(value: &[u8]) -> Result<ChunkMeta> {
    ChunkMeta::deserialize(value)
        .map_err(|e| Error::deserialize_err("ChunkMeta", "meta_inspect", value, e))
}

/// Format a used_size prefix key. A prefix is the leading `prefix_len` bytes
/// of the chunk id; when it is exactly 4 bytes (the common case) it is shown
/// as a little-endian u32 so buckets line up numerically. Other lengths fall
/// back to hex.
fn fmt_prefix(prefix: &[u8]) -> String {
    if prefix.len() == 4 {
        u32::from_le_bytes(prefix.try_into().unwrap()).to_string()
    } else {
        hex::encode(prefix)
    }
}

fn main() -> Result<()> {
    let args = Args::parse();
    let mut issues = 0u64;

    // Memory-sensitive accumulators are only built when the corresponding
    // report is requested. On huge databases (hundreds of millions of chunks)
    // `effective_primary` / `pos_to_id` would otherwise grow to tens of GB
    // during pass 1 even though the default run never uses them.
    let need_effective_primary = args.gc_days > 0;
    let need_pos_to_id = args.pos_check;

    let config = RocksDBConfig {
        path: args.path,
        create: false,
        read_only: true,
        ..Default::default()
    };
    let rocksdb = RocksDB::open::<MetaMergeOp>(&config)?;

    let version = match rocksdb.get(MetaKey::version_key())? {
        Some(v) if !v.is_empty() => v[0],
        _ => 0,
    };
    let prefix_len = match rocksdb.get(MetaKey::used_size_prefix_len_key())? {
        Some(v) if v.len() == 4 => u32::from_le_bytes([v[0], v[1], v[2], v[3]]) as usize,
        _ if version >= MetaStore::V6_MIXED_CHUNK_ID_KEYS => {
            return Err(Error::MetaError(
                "V6 database has no valid prefix_len".into(),
            ));
        }
        _ => 0,
    };
    let schema = KeySchema::from_version(version, prefix_len)?;

    section("Schema");
    {
        let mut table = new_table(vec!["Key", "Value", "Status"]);
        table.add_row(vec![
            cell("version", None),
            cell(version.to_string(), None),
            if version == MetaStore::LATEST_VERSION {
                cell("current", Some(Color::Green))
            } else {
                issues += 1;
                cell(
                    format!(
                        "conversion required (latest = {})",
                        MetaStore::LATEST_VERSION
                    ),
                    Some(Color::Yellow),
                )
            },
        ]);
        table.add_row(vec![
            cell("used_size_prefix_len", None),
            cell(prefix_len.to_string(), None),
            cell("", None),
        ]);
        println!("{table}");
    }

    // ---- Pass 1: chunk meta ----
    let mut size_classes: BTreeMap<u64, SizeClassStat> = BTreeMap::new();
    let mut pos_to_id: HashMap<u64, Vec<u8>> = HashMap::new();
    let mut used_by_prefix: HashMap<Vec<u8>, u64> = HashMap::new();
    let mut effective_primary: HashMap<Vec<u8>, u32> = HashMap::new();
    let mut inline_count = 0u64;
    let mut inline_bytes = 0u64;
    let mut ondisk_count = 0u64;
    let mut ondisk_bytes = 0u64;
    let mut zero_len = 0u64;
    let mut uncommitted = 0u64;
    let mut missing_frag_checksums = 0u64;
    let mut meta_ts_min = u64::MAX;
    let mut meta_ts_max = 0u64;

    let chunk_meta_prefix = MetaKey::chunk_meta_key_prefix();
    section(&format!(
        "Chunk Meta ({} schema, prefix {})",
        schema.label(),
        chunk_meta_prefix.as_ref()[0]
    ));
    let mut keys_table = new_table(vec!["#", "chunk_id", "key (hex)", "key len"]);
    let mut meta_idx = 0u64;
    let (meta_count, meta_errors) = scan_prefix_report(
        &rocksdb,
        "chunk meta",
        chunk_meta_prefix.as_ref(),
        |key, value| {
            let chunk_id = schema.parse_chunk_id(key);
            if meta_idx < args.limit as u64 {
                keys_table.add_row(vec![
                    cell(meta_idx.to_string(), Some(Color::DarkGrey)),
                    cell(hex::encode(chunk_id.as_slice()), None),
                    cell(hex::encode(key), None),
                    cell(key.len().to_string(), None),
                ]);
            }
            let meta = deserialize_meta(value)?;
            meta.validate_positions()?;

            meta_ts_min = meta_ts_min.min(meta.timestamp);
            meta_ts_max = meta_ts_max.max(meta.timestamp);
            if need_effective_primary {
                effective_primary.insert(chunk_id.to_vec(), meta.access_timestamp.primary_ts());
            }

            if meta.len == 0 {
                zero_len += 1;
            }
            if meta.uncommitted {
                uncommitted += 1;
            }
            if meta.len > 0 && meta.fragment_checksums.is_empty() {
                missing_frag_checksums += 1;
            }

            if meta.is_inline() {
                inline_count += 1;
                inline_bytes += meta.len as u64;
            } else {
                ondisk_count += 1;
                ondisk_bytes += meta.len as u64;
                let mut remaining = meta.len as u64;
                for pos in meta.positions() {
                    let size = pos.chunk_size().0;
                    let stat = size_classes.entry(size).or_default();
                    stat.blocks += 1;
                    stat.data_bytes += remaining.min(size);
                    remaining = remaining.saturating_sub(size);
                    if need_pos_to_id {
                        pos_to_id.insert(pos.0, chunk_id.to_vec());
                    }
                }
                let mut prefix = chunk_id.to_vec();
                prefix.resize(prefix_len, 0);
                *used_by_prefix.entry(prefix).or_insert(0) += meta.capacity() as u64;
            }
            meta_idx += 1;
            Ok(())
        },
    )?;
    issues += meta_errors;
    println!("{keys_table}");
    if meta_idx > args.limit as u64 {
        println!(
            "{}",
            warn(&format!(
                "… and {} more (use --limit to show more)",
                fmt_num(meta_idx - args.limit as u64)
            ))
        );
    }

    let mut table = new_table(vec!["Metric", "Value"]);
    let mut row = |metric: &str, value: String, color: Option<Color>| {
        table.add_row(vec![cell(metric, None), cell(value, color)]);
    };
    row("total chunks", fmt_num(meta_count), None);
    row(
        "parse errors",
        fmt_num(meta_errors),
        if meta_errors > 0 {
            Some(Color::Red)
        } else {
            None
        },
    );
    row(
        "inline",
        format!(
            "{} chunks, {} data bytes",
            fmt_num(inline_count),
            fmt_num(inline_bytes)
        ),
        None,
    );
    row(
        "on-disk",
        format!(
            "{} chunks, {} data bytes",
            fmt_num(ondisk_count),
            fmt_num(ondisk_bytes)
        ),
        None,
    );
    row(
        "zero-len chunks",
        fmt_num(zero_len),
        if zero_len > 0 {
            Some(Color::Yellow)
        } else {
            None
        },
    );
    row(
        "uncommitted flag set",
        fmt_num(uncommitted),
        if uncommitted > 0 {
            Some(Color::Yellow)
        } else {
            None
        },
    );
    row(
        "missing fragment checksums",
        fmt_num(missing_frag_checksums),
        if missing_frag_checksums > 0 {
            Some(Color::Yellow)
        } else {
            None
        },
    );
    if meta_ts_min != u64::MAX {
        row("write timestamp (min)", fmt_micros(meta_ts_min), None);
        row("write timestamp (max)", fmt_micros(meta_ts_max), None);
    }
    println!("{table}");

    if !size_classes.is_empty() {
        let mut table = new_table(vec!["Size", "Blocks", "Data bytes", "Disk bytes", "Util"]);
        for (size, stat) in &size_classes {
            let disk = stat.blocks * size;
            let util = if disk > 0 {
                stat.data_bytes as f64 / disk as f64 * 100.0
            } else {
                0.0
            };
            table.add_row(vec![
                cell(Size::new(*size).to_string(), None),
                cell(fmt_num(stat.blocks), None),
                cell(fmt_num(stat.data_bytes), None),
                cell(fmt_num(disk), None),
                cell(format!("{util:.1}%"), None),
            ]);
        }
        println!("{}", "By size class:".bold());
        println!("{table}");
    }

    // ---- Pass 2: group bits (prefix 2) ----
    let mut group_stats: BTreeMap<u64, GroupStat> = BTreeMap::new();
    let (group_count, group_errors) = scan_prefix_report(
        &rocksdb,
        "group bits",
        MetaKey::group_bits_key_prefix().as_ref(),
        |key, value| {
            let group_id = MetaKey::parse_group_bits_key(key)?;
            let state = GroupState::from(value)?;
            let stat = group_stats.entry(group_id.chunk_size().0).or_default();
            stat.groups += 1;
            if state.is_empty() {
                stat.empty += 1;
            } else if state.is_full() {
                stat.full += 1;
            } else {
                stat.active += 1;
                stat.active_slots += state.count() as u64;
            }
            Ok(())
        },
    )?;
    issues += group_errors;
    section("Group Bits (prefix 2)");
    println!("groups total: {}", fmt_num(group_count));
    let mut table = new_table(vec![
        "Size",
        "Groups",
        "Full",
        "Active",
        "Empty",
        "Allocated",
        "Reserved",
        "Used slots",
        "Status",
    ]);
    for (size, stat) in &group_stats {
        let slot_total = (stat.full + stat.active + stat.empty) * GroupState::TOTAL_BITS as u64;
        let allocated = slot_total * size;
        let used_slots = stat.full * GroupState::TOTAL_BITS as u64 + stat.active_slots;
        let reserved = allocated - used_slots * size;
        let mismatch = size_classes
            .get(size)
            .map(|m| m.blocks != used_slots)
            .unwrap_or(false);
        if mismatch {
            issues += 1;
        }
        table.add_row(vec![
            cell(Size::new(*size).to_string(), None),
            cell(fmt_num(stat.groups), None),
            cell(fmt_num(stat.full), None),
            cell(fmt_num(stat.active), None),
            cell(fmt_num(stat.empty), None),
            cell(Size::new(allocated).to_string(), None),
            cell(Size::new(reserved).to_string(), None),
            cell(fmt_num(used_slots), None),
            cell(
                if mismatch {
                    format!("MISMATCH (meta counts {})", size_classes[size].blocks)
                } else {
                    String::new()
                },
                if mismatch { Some(Color::Red) } else { None },
            ),
        ]);
    }
    // size classes present in chunk meta but with no group bits.
    for size in size_classes.keys() {
        if !group_stats.contains_key(size) {
            issues += 1;
            table.add_row(vec![
                cell(Size::new(*size).to_string(), Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell("—", Some(Color::Red)),
                cell(
                    format!(
                        "NO group bits but {} blocks reference this size",
                        size_classes[size].blocks
                    ),
                    Some(Color::Red),
                ),
            ]);
        }
    }
    if group_errors > 0 {
        issues += group_errors;
        println!(
            "{}",
            warn(&format!(
                "group bits parse errors: {}",
                fmt_num(group_errors)
            ))
        );
    }
    println!("{table}");

    // ---- Pass 3: used size (prefix 4) ----
    let mut used_mismatch = 0u64;
    let mut used_table = new_table(vec!["Prefix", "Stored", "Computed", "Status"]);
    let (used_count, used_errors) = scan_prefix(
        &rocksdb,
        MetaKey::used_size_key_prefix().as_ref(),
        |key, value| {
            if value.len() != 8 {
                return Err(Error::InvalidArg(format!(
                    "bad used size value length {}",
                    value.len()
                )));
            }
            let stored = u64::from_le_bytes(value.try_into().unwrap());
            let prefix_key = key[1..].to_vec();
            let computed = used_by_prefix.get(&prefix_key).copied().unwrap_or(0);
            let ok = stored == computed;
            if !ok {
                used_mismatch += 1;
            }
            used_table.add_row(vec![
                cell(fmt_prefix(&prefix_key), None),
                cell(Size::new(stored).to_string(), None),
                cell(Size::new(computed).to_string(), None),
                cell(
                    if ok {
                        "OK".to_string()
                    } else {
                        "MISMATCH".to_string()
                    },
                    if ok {
                        Some(Color::Green)
                    } else {
                        Some(Color::Red)
                    },
                ),
            ]);
            Ok(())
        },
    )?;
    issues += used_mismatch + used_errors;
    section("Used Size (prefix 4)");
    println!(
        "entries: {}, parse errors: {}, mismatches vs chunk meta: {}",
        fmt_num(used_count),
        fmt_num(used_errors),
        if used_mismatch > 0 {
            err(&fmt_num(used_mismatch))
        } else {
            fmt_num(used_mismatch)
        }
    );
    if used_count > 0 {
        println!("{used_table}");
    }

    // ---- Pass 4: pos -> chunk (prefix 3) ----
    // Skipped unless --pos-check. Building `pos_to_id` in pass 1 (one entry
    // per on-disk chunk) and the `pos_in_db` set here is the main memory cost
    // of this tool on large databases, so both stay off by default.
    section("Pos -> Chunk (prefix 3)");
    if !args.pos_check {
        println!("{}", warn("skipped (pass --pos-check to enable)"));
    } else {
        let mut pos_in_db: HashSet<u64> = HashSet::new();
        let mut orphan_pos = 0u64;
        let (pos_count, pos_errors) = scan_prefix_report(
            &rocksdb,
            "pos -> chunk",
            MetaKey::pos_to_chunk_key_prefix().as_ref(),
            |key, value| {
                let pos = MetaKey::parse_pos_to_chunk_key(key)?;
                pos_in_db.insert(pos.0);
                match pos_to_id.get(&pos.0) {
                    Some(id) if id.as_slice() == value => {}
                    _ => orphan_pos += 1,
                }
                Ok(())
            },
        )?;
        let missing_pos = pos_to_id
            .keys()
            .filter(|pos| !pos_in_db.contains(pos))
            .count() as u64;
        issues += orphan_pos + missing_pos + pos_errors;
        {
            let mut table = new_table(vec!["Metric", "Value"]);
            table.add_row(vec![cell("entries", None), cell(fmt_num(pos_count), None)]);
            table.add_row(vec![
                cell("parse errors", None),
                cell(
                    fmt_num(pos_errors),
                    if pos_errors > 0 {
                        Some(Color::Red)
                    } else {
                        None
                    },
                ),
            ]);
            table.add_row(vec![
                cell("orphan / mismatched keys", None),
                cell(
                    fmt_num(orphan_pos),
                    if orphan_pos > 0 {
                        Some(Color::Red)
                    } else {
                        None
                    },
                ),
            ]);
            table.add_row(vec![
                cell("meta positions missing here", None),
                cell(
                    fmt_num(missing_pos),
                    if missing_pos > 0 {
                        Some(Color::Red)
                    } else {
                        None
                    },
                ),
            ]);
            println!("{table}");
        }
    }

    // ---- Pass 5: timestamp index ----
    let mut ts_min = u64::MAX;
    let mut ts_max = 0u64;
    let timestamp_prefix = MetaKey::timestamp_key_prefix();
    let (ts_count, ts_errors) = scan_prefix_report(
        &rocksdb,
        "timestamp index",
        timestamp_prefix.as_ref(),
        |key, _| {
            let (ts, _chunk_id) = MetaKey::parse_timestamp_key(key, prefix_len)?;
            ts_min = ts_min.min(ts);
            ts_max = ts_max.max(ts);
            Ok(())
        },
    )?;
    issues += ts_errors;
    section(&format!(
        "Timestamp Index (prefix {})",
        timestamp_prefix.as_ref()[0]
    ));
    {
        let mut table = new_table(vec!["Metric", "Value"]);
        table.add_row(vec![cell("entries", None), cell(fmt_num(ts_count), None)]);
        table.add_row(vec![
            cell("parse errors", None),
            cell(
                fmt_num(ts_errors),
                if ts_errors > 0 {
                    Some(Color::Red)
                } else {
                    None
                },
            ),
        ]);
        if ts_count > 0 {
            table.add_row(vec![cell("earliest", None), cell(fmt_micros(ts_min), None)]);
            table.add_row(vec![cell("latest", None), cell(fmt_micros(ts_max), None)]);
        }
        println!("{table}");
    }

    // ---- Pass 6: access timestamp ----
    let mut at_old_format = 0u64;
    let mut primary_min = u32::MAX;
    let mut primary_max = 0u32;
    let mut secondary_min = u32::MAX;
    let mut secondary_max = 0u32;
    let mut access_count_sum = 0u64;
    let mut access_count_max = 0u32;
    let access_timestamp_prefix = MetaKey::access_timestamp_key_prefix();
    let (at_total, at_errors) = scan_prefix_report(
        &rocksdb,
        "access timestamp",
        access_timestamp_prefix.as_ref(),
        |key, value| {
            let chunk_id = schema.parse_chunk_id(key);
            let (ts, count) = match value.len() {
                12 => {
                    let ts = u64::from_le_bytes(value[..8].try_into().unwrap());
                    (ts, u32::from_le_bytes(value[8..12].try_into().unwrap()))
                }
                8 => {
                    at_old_format += 1;
                    (u64::from_le_bytes(value[..8].try_into().unwrap()), 0)
                }
                other => {
                    return Err(Error::InvalidArg(format!(
                        "bad access timestamp value length {other}"
                    )))
                }
            };
            let access = AccessTimestamp::from_u64(ts);
            primary_min = primary_min.min(access.primary_ts());
            primary_max = primary_max.max(access.primary_ts());
            secondary_min = secondary_min.min(access.secondary_ts());
            secondary_max = secondary_max.max(access.secondary_ts());
            access_count_sum += count as u64;
            access_count_max = access_count_max.max(count);
            if need_effective_primary {
                effective_primary
                    .entry(chunk_id.to_vec())
                    .and_modify(|p| *p = (*p).max(access.primary_ts()))
                    .or_insert(access.primary_ts());
            }
            Ok(())
        },
    )?;
    issues += at_errors;
    section(&format!(
        "Access Timestamp (prefix {})",
        access_timestamp_prefix.as_ref()[0]
    ));
    println!(
        "entries: {}, parse errors: {}",
        fmt_num(at_total),
        fmt_num(at_errors)
    );
    if at_old_format > 0 {
        println!(
            "{}",
            warn(&format!(
                "{} entries use the old 8-byte format (access_count = 0)",
                fmt_num(at_old_format)
            ))
        );
    }
    if at_total > 0 {
        let mut table = new_table(vec!["Field", "Min", "Max"]);
        table.add_row(vec![
            cell("primary_ts", None),
            cell(
                format!(
                    "{} ({})",
                    fmt_num(primary_min as u64),
                    fmt_secs(primary_min as i64)
                ),
                None,
            ),
            cell(
                format!(
                    "{} ({})",
                    fmt_num(primary_max as u64),
                    fmt_secs(primary_max as i64)
                ),
                None,
            ),
        ]);
        table.add_row(vec![
            cell("secondary_ts", None),
            cell(
                format!(
                    "{} ({})",
                    fmt_num(secondary_min as u64),
                    fmt_secs(secondary_min as i64)
                ),
                None,
            ),
            cell(
                format!(
                    "{} ({})",
                    fmt_num(secondary_max as u64),
                    fmt_secs(secondary_max as i64)
                ),
                None,
            ),
        ]);
        table.add_row(vec![
            cell("access_count", None),
            cell(format!("total {}", fmt_num(access_count_sum)), None),
            cell(format!("max {}", fmt_num(access_count_max as u64)), None),
        ]);
        println!("{table}");
    }

    // ---- GC candidates ----
    if args.gc_days > 0 && !effective_primary.is_empty() {
        let days_secs = args.gc_days.saturating_mul(86400);
        let cutoff = AccessTimestamp::now_secs()
            .saturating_sub(u32::try_from(days_secs).unwrap_or(u32::MAX));
        let mut candidates: Vec<(u32, Vec<u8>)> = effective_primary
            .iter()
            .filter(|(_, &primary)| primary == 0 || primary < cutoff)
            .map(|(id, &primary)| (primary, id.clone()))
            .collect();
        candidates.sort();
        let never = candidates.iter().filter(|(p, _)| *p == 0).count();
        section(&format!(
            "GC Candidates (> {} days since last access)",
            args.gc_days
        ));
        println!(
            "total candidates: {}, never accessed: {}",
            fmt_num(candidates.len() as u64),
            fmt_num(never as u64)
        );
        let mut table = new_table(vec!["Chunk ID", "Last primary_ts", "Last access"]);
        for (primary, id) in &candidates {
            table.add_row(vec![
                cell(hex::encode(id), None),
                cell(fmt_num(*primary as u64), None),
                cell(
                    if *primary == 0 {
                        "never accessed".to_string()
                    } else {
                        fmt_secs(*primary as i64)
                    },
                    if *primary == 0 {
                        Some(Color::Yellow)
                    } else {
                        None
                    },
                ),
            ]);
        }
        println!("{table}");
    }

    // ---- WAL / recovery queues ----
    section("Writing Chunks (prefix 9, uncommitted)");
    let mut wc_table = new_table(vec!["Chunk ID", "is_remove"]);
    let (wc_total, wc_errors) = scan_prefix(
        &rocksdb,
        MetaKey::writing_chunk_key_prefix().as_ref(),
        |key, value| {
            let chunk_id = MetaKey::parse_writing_chunk_key(key)?;
            let mut buf = value;
            let _meta = ChunkMeta::deserialize_from(&mut buf)
                .map_err(|e| Error::deserialize_err("ChunkMeta", "writing_chunk", value, e))?;
            let is_remove = if buf.is_empty() {
                false
            } else {
                bool::deserialize_from(&mut buf)
                    .map_err(|e| Error::deserialize_err("bool", "writing_chunk", value, e))?
            };
            wc_table.add_row(vec![
                cell(hex::encode(chunk_id.as_slice()), None),
                cell(
                    is_remove.to_string(),
                    if is_remove { Some(Color::Yellow) } else { None },
                ),
            ]);
            Ok(())
        },
    )?;
    issues += wc_errors;
    println!(
        "total: {}, parse errors: {}",
        fmt_num(wc_total),
        fmt_num(wc_errors)
    );
    if wc_total > 0 {
        println!("{wc_table}");
    }

    section("Backfill Queue (prefix 10)");
    let mut bf_table = new_table(vec!["Chunk ID"]);
    let (bf_total, bf_errors) = scan_prefix(
        &rocksdb,
        MetaKey::backfill_key_prefix().as_ref(),
        |key, _| {
            let chunk_id = key[1..].to_vec();
            bf_table.add_row(vec![cell(hex::encode(&chunk_id), None)]);
            Ok(())
        },
    )?;
    issues += bf_errors;
    println!(
        "total: {}, parse errors: {}",
        fmt_num(bf_total),
        fmt_num(bf_errors)
    );
    if bf_total > 0 {
        println!("{bf_table}");
    }

    section("Dirty Chunks (legacy prefix 11 / epoch prefix 20)");
    let mut dirty_table = new_table(vec!["Epoch", "Chunk ID"]);
    let mut dirty_total = 0;
    let mut dirty_errors = 0;
    for prefix in [
        MetaKey::dirty_chunk_key_prefix(),
        MetaKey::dirty_chunk_epoch_key_prefix(),
    ] {
        let (total, errors) = scan_prefix(&rocksdb, prefix.as_ref(), |key, _| {
            let (epoch, chunk_id) = if key[0] == MetaKey::DIRTY_CHUNK_KEY_PREFIX {
                ("legacy".to_string(), MetaKey::parse_dirty_chunk_key(key)?)
            } else {
                let (epoch, chunk_id) = MetaKey::parse_dirty_chunk_epoch_key(key)?;
                (epoch.to_string(), chunk_id)
            };
            dirty_table.add_row(vec![cell(epoch, None), cell(hex::encode(&chunk_id), None)]);
            Ok(())
        })?;
        dirty_total += total;
        dirty_errors += errors;
    }
    issues += dirty_errors;
    println!(
        "total: {}, parse errors: {}",
        fmt_num(dirty_total),
        fmt_num(dirty_errors)
    );
    if dirty_total > 0 {
        println!("{dirty_table}");
    }

    println!();
    section("Summary");
    if issues == 0 {
        println!("{}", ok("No issues detected."));
    } else {
        println!(
            "{}",
            err(&format!(
                "Detected {} issue(s) — see red/yellow rows above",
                fmt_num(issues)
            ))
        );
    }
    Ok(())
}
