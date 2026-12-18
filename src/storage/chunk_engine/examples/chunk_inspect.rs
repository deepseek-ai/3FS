//! Read-only inspection of one chunk in a live chunk-engine directory.
//!
//! Opens `<engine>/meta` with `MetaStore::open_for_inspection` (read-only, no
//! version upgrade, no WAL writes), looks up the stored `ChunkMeta`, locates
//! every physical extent in the cluster files and (unless `--no-data`) reads the
//! logical chunk back to verify the chunk/fragment CRC32C checksums against the
//! stored metadata. Prints a single JSON object; never writes to the target.

use chunk_engine::*;
use clap::Parser;
use std::fmt::Write as _;
use std::os::unix::fs::FileExt;
use std::{fs::File, path::PathBuf};

#[derive(Debug, Parser)]
#[command(version, about)]
struct Args {
    /// Engine root (contains `meta/` and the per-size-class cluster files).
    engine_path: PathBuf,
    /// Chain/engine prefix id stored in the metadata keys (u32, native LE bytes).
    #[arg(long)]
    chain_id: u32,
    /// Chunk id as dashed hex, e.g. 00000000-00000000-AD2B0000-00000000.
    #[arg(long)]
    chunk_id: String,
    /// Do not read the chunk data from the cluster files.
    #[arg(long)]
    no_data: bool,
}

/// Minimal JSON value tree so the tool needs no extra dependency.
enum Json {
    Null,
    Bool(bool),
    Num(u64),
    Str(String),
    Arr(Vec<Json>),
    Obj(Vec<(&'static str, Json)>),
}

impl Json {
    fn str(value: &str) -> Self {
        Self::Str(value.to_owned())
    }

    fn render(&self, indent: usize, out: &mut String) {
        let pad = |out: &mut String, levels: usize| out.push_str(&"  ".repeat(levels));
        match self {
            Self::Null => out.push_str("null"),
            Self::Bool(value) => out.push_str(if *value { "true" } else { "false" }),
            Self::Num(value) => {
                let _ = write!(out, "{value}");
            }
            Self::Str(value) => {
                out.push('"');
                for c in value.chars() {
                    match c {
                        '"' => out.push_str("\\\""),
                        '\\' => out.push_str("\\\\"),
                        '\n' => out.push_str("\\n"),
                        '\r' => out.push_str("\\r"),
                        '\t' => out.push_str("\\t"),
                        c if (c as u32) < 0x20 => {
                            let _ = write!(out, "\\u{:04x}", c as u32);
                        }
                        c => out.push(c),
                    }
                }
                out.push('"');
            }
            Self::Arr(items) => {
                if items.is_empty() {
                    out.push_str("[]");
                    return;
                }
                out.push_str("[\n");
                for (index, item) in items.iter().enumerate() {
                    pad(out, indent + 1);
                    item.render(indent + 1, out);
                    if index + 1 < items.len() {
                        out.push(',');
                    }
                    out.push('\n');
                }
                pad(out, indent);
                out.push(']');
            }
            Self::Obj(fields) => {
                if fields.is_empty() {
                    out.push_str("{}");
                    return;
                }
                out.push_str("{\n");
                for (index, (key, value)) in fields.iter().enumerate() {
                    pad(out, indent + 1);
                    let _ = write!(out, "\"{key}\": ");
                    value.render(indent + 1, out);
                    if index + 1 < fields.len() {
                        out.push(',');
                    }
                    out.push('\n');
                }
                pad(out, indent);
                out.push('}');
            }
        }
    }
}

fn parse_chunk_id(text: &str) -> anyhow::Result<Vec<u8>> {
    let hex: String = text.chars().filter(|c| *c != '-').collect();
    anyhow::ensure!(
        hex.len() % 2 == 0,
        "chunk id has an odd number of hex digits"
    );
    let mut bytes = Vec::with_capacity(hex.len() / 2);
    for pair in hex.as_bytes().chunks(2) {
        let pair = std::str::from_utf8(pair)?;
        bytes.push(u8::from_str_radix(pair, 16)?);
    }
    Ok(bytes)
}

fn hex_bytes(bytes: &[u8]) -> String {
    hex::encode(bytes)
}

fn hex_u32(value: u32) -> String {
    format!("0x{value:08X}")
}

fn position_json(pos: Position) -> Json {
    Json::Obj(vec![
        ("position", Json::Num(pos.0)),
        ("chunk_size_bytes", Json::Num(pos.chunk_size().0)),
        ("cluster", Json::Num(u64::from(pos.cluster()))),
        ("group", Json::Num(u64::from(pos.group()))),
        ("index", Json::Num(u64::from(pos.index()))),
        ("file_offset", Json::Num(pos.offset().0)),
    ])
}

fn main() -> anyhow::Result<()> {
    let args = Args::parse();
    let engine_path = &args.engine_path;
    let chunk_id = parse_chunk_id(&args.chunk_id)?;
    anyhow::ensure!(
        chunk_id.len() == 16,
        "chunk id must be 16 bytes (32 hex digits), got {}",
        chunk_id.len()
    );
    let prefix = args.chain_id.to_le_bytes();
    let mut raw_id = prefix.to_vec();
    raw_id.extend_from_slice(&chunk_id);

    let meta_config = MetaStoreConfig {
        rocksdb: RocksDBConfig {
            path: engine_path.join("meta"),
            create: false,
            read_only: true,
            use_direct_io_for_wal: false,
            use_direct_reads: false,
            max_background_jobs: 8,
            block_cache_size: 0,
            stats_level: StatsLevel::default(),
        },
        prefix_len: prefix.len(),
    };
    let store = MetaStore::open_for_inspection(&meta_config)?;
    let version = store.get_version()?;
    let meta = store.get_chunk_meta(&raw_id)?;

    let mut root: Vec<(&'static str, Json)> = vec![
        ("engine_path", Json::str(&engine_path.display().to_string())),
        (
            "meta_path",
            Json::str(&engine_path.join("meta").display().to_string()),
        ),
        ("meta_version", Json::Num(u64::from(version))),
        ("chain_id", Json::Num(u64::from(args.chain_id))),
        ("prefix_hex", Json::str(&hex_bytes(&prefix))),
        ("chunk_id", Json::str(&args.chunk_id)),
        ("chunk_id_hex", Json::str(&hex_bytes(&chunk_id))),
        ("engine_raw_id_hex", Json::str(&hex_bytes(&raw_id))),
    ];

    let Some(meta) = meta else {
        root.push(("found", Json::Bool(false)));
        root.push(("meta", Json::Null));
        root.push(("extents", Json::Null));
        root.push(("verification", Json::Null));
        root.push(("result", Json::str("not-found")));
        let mut out = String::new();
        Json::Obj(root).render(0, &mut out);
        println!("{out}");
        return Ok(());
    };

    let fragment_checksums: Vec<Json> = meta
        .fragment_checksums
        .iter()
        .map(|value| Json::Num(u64::from(*value)))
        .collect();
    let fragment_checksums_hex: Vec<Json> = meta
        .fragment_checksums
        .iter()
        .map(|value| Json::str(&hex_u32(*value)))
        .collect();
    let positions: Vec<Json> = meta.positions().map(position_json).collect();
    let capacity = meta.capacity();
    let inline_data = meta
        .inline_data
        .as_ref()
        .map(|data| Json::str(&hex_bytes(data.as_slice())))
        .unwrap_or(Json::Null);
    let meta_json = Json::Obj(vec![
        ("pos", position_json(meta.pos)),
        ("positions", Json::Arr(positions)),
        (
            "additional_positions",
            Json::Num(meta.additional_positions.len() as u64),
        ),
        ("len", Json::Num(u64::from(meta.len))),
        ("capacity", Json::Num(u64::from(capacity))),
        (
            "remaining_capacity",
            Json::Num(u64::from(capacity.saturating_sub(meta.len))),
        ),
        ("chain_ver", Json::Num(u64::from(meta.chain_ver))),
        ("chunk_ver", Json::Num(u64::from(meta.chunk_ver))),
        ("checksum", Json::Num(u64::from(meta.checksum))),
        ("checksum_hex", Json::str(&hex_u32(meta.checksum))),
        ("storage_checksum", Json::Num(u64::from(!meta.checksum))),
        ("storage_checksum_hex", Json::str(&hex_u32(!meta.checksum))),
        ("fragment_checksums", Json::Arr(fragment_checksums)),
        ("fragment_checksums_hex", Json::Arr(fragment_checksums_hex)),
        ("timestamp_us", Json::Num(meta.timestamp)),
        ("timestamp_unix_s", Json::Num(meta.timestamp / 1_000_000)),
        (
            "access_timestamp_raw",
            Json::Num(meta.access_timestamp.as_u64()),
        ),
        (
            "primary_ts",
            Json::Num(u64::from(meta.access_timestamp.primary_ts())),
        ),
        (
            "secondary_ts",
            Json::Num(u64::from(meta.access_timestamp.secondary_ts())),
        ),
        ("access_count", Json::Num(u64::from(meta.access_count))),
        ("etag_hex", Json::str(&hex_bytes(meta.etag.as_slice()))),
        ("uncommitted", Json::Bool(meta.uncommitted)),
        ("inline", Json::Bool(meta.is_inline())),
        ("inline_data_hex", inline_data),
        ("last_request_id", Json::Num(meta.last_request_id)),
        ("last_client_low", Json::Num(meta.last_client_low)),
        ("last_client_high", Json::Num(meta.last_client_high)),
    ]);

    let mut extents: Vec<Json> = Vec::new();
    let mut data: Vec<u8> = Vec::new();
    let mut read_error: Option<String> = None;
    if !meta.is_inline() {
        let mut logical = 0u64;
        for (index, pos) in meta.positions().enumerate() {
            let slot = pos.chunk_size().0;
            let logical_bytes = (u64::from(meta.len)).saturating_sub(logical).min(slot);
            let file_path = engine_path
                .join(pos.chunk_size().to_string())
                .join(format!("{:02X}", pos.cluster()));
            let mut fields: Vec<(&'static str, Json)> = vec![
                ("index", Json::Num(index as u64)),
                ("position", position_json(pos)),
                ("file", Json::str(&file_path.display().to_string())),
                ("slot_capacity_bytes", Json::Num(slot)),
                ("logical_bytes", Json::Num(logical_bytes)),
            ];
            if args.no_data {
                fields.push(("file_len", Json::Null));
                fields.push(("within_file", Json::Null));
                fields.push(("read", Json::Bool(false)));
            } else {
                match File::open(&file_path) {
                    Ok(file) => {
                        let file_len = file.metadata()?.len();
                        let offset = pos.offset().0;
                        let within_file = offset + logical_bytes <= file_len;
                        fields.push(("file_len", Json::Num(file_len)));
                        fields.push(("within_file", Json::Bool(within_file)));
                        if logical_bytes > 0 {
                            let mut buf = vec![0u8; logical_bytes as usize];
                            match file.read_exact_at(&mut buf, offset) {
                                Ok(()) => {
                                    data.extend_from_slice(&buf);
                                    fields.push(("read", Json::Bool(true)));
                                }
                                Err(error) => {
                                    let message = format!(
                                        "read {} at offset {} failed: {error}",
                                        file_path.display(),
                                        offset
                                    );
                                    if read_error.is_none() {
                                        read_error = Some(message.clone());
                                    }
                                    fields.push(("read", Json::Bool(false)));
                                    fields.push(("error", Json::str(&message)));
                                }
                            }
                        } else {
                            fields.push(("read", Json::Bool(true)));
                        }
                    }
                    Err(error) => {
                        let message = format!("open {} failed: {error}", file_path.display());
                        if read_error.is_none() {
                            read_error = Some(message.clone());
                        }
                        fields.push(("file_len", Json::Null));
                        fields.push(("within_file", Json::Null));
                        fields.push(("read", Json::Bool(false)));
                        fields.push(("error", Json::str(&message)));
                    }
                }
            }
            extents.push(Json::Obj(fields));
            logical += slot;
        }
    }

    let verification = if args.no_data {
        Json::Obj(vec![
            ("checked", Json::Bool(false)),
            ("reason", Json::str("no-data")),
        ])
    } else if meta.is_inline() {
        Json::Obj(vec![
            ("checked", Json::Bool(false)),
            ("reason", Json::str("inline")),
        ])
    } else if let Some(error) = &read_error {
        Json::Obj(vec![
            ("checked", Json::Bool(false)),
            ("error", Json::str(error)),
        ])
    } else {
        let computed_checksum = crc_fast::crc32_iscsi(&data);
        let fragments: Vec<u32> = data
            .chunks(FRAGMENT_SIZE)
            .map(crc_fast::crc32_iscsi)
            .collect();
        let stored = meta.fragment_checksums.as_slice();
        let mismatched: Vec<Json> = stored
            .iter()
            .zip(&fragments)
            .enumerate()
            .filter(|(_, (stored, computed))| stored != computed)
            .map(|(index, (stored, computed))| {
                Json::Obj(vec![
                    ("index", Json::Num(index as u64)),
                    ("expected", Json::Num(u64::from(*stored))),
                    ("computed", Json::Num(u64::from(*computed))),
                ])
            })
            .collect();
        Json::Obj(vec![
            ("checked", Json::Bool(true)),
            ("logical_bytes_read", Json::Num(data.len() as u64)),
            (
                "chunk_checksum_expected",
                Json::Num(u64::from(meta.checksum)),
            ),
            (
                "chunk_checksum_computed",
                Json::Num(u64::from(computed_checksum)),
            ),
            (
                "chunk_checksum_match",
                Json::Bool(meta.checksum == computed_checksum),
            ),
            (
                "storage_view_checksum_computed",
                Json::Num(u64::from(!computed_checksum)),
            ),
            ("stored_fragments", Json::Num(stored.len() as u64)),
            ("computed_fragments", Json::Num(fragments.len() as u64)),
            (
                "fragment_checksums_match",
                Json::Bool(stored == fragments.as_slice()),
            ),
            ("mismatched_fragments", Json::Arr(mismatched)),
        ])
    };

    let checked_ok = match &verification {
        Json::Obj(fields) => {
            let get_bool = |key: &str| {
                fields
                    .iter()
                    .find(|(name, _)| *name == key)
                    .and_then(|(_, value)| match value {
                        Json::Bool(value) => Some(*value),
                        _ => None,
                    })
            };
            if !get_bool("checked").unwrap_or(false) {
                None
            } else {
                Some(
                    get_bool("chunk_checksum_match").unwrap_or(false)
                        && get_bool("fragment_checksums_match").unwrap_or(false),
                )
            }
        }
        _ => None,
    };
    let result = if args.no_data {
        "metadata-only"
    } else if meta.is_inline() {
        "inline"
    } else if read_error.is_some() {
        "read-error"
    } else if checked_ok == Some(true) {
        "ok"
    } else {
        "mismatch"
    };

    root.push(("found", Json::Bool(true)));
    root.push(("meta", meta_json));
    root.push(("extents", Json::Arr(extents)));
    root.push(("verification", verification));
    root.push(("result", Json::str(result)));

    let mut out = String::new();
    Json::Obj(root).render(0, &mut out);
    println!("{out}");
    Ok(())
}
