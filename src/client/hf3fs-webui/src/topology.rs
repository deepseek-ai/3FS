//! File / blob topology inspection.
//!
//! Two views are built here, shared by the HTML pages and the JSON API:
//!
//! * **File topology** (`inspect_file`): one live meta `stat` by path resolves
//!   the inode and layout, the chunk at a byte offset is derived from the
//!   layout (`offset / chunkSize`, the layout version is the chunk *track*),
//!   and the chunk's chain is resolved through the inode layout's chain
//!   descriptor (ChainRange / ChainList) and the routing-info chain table.
//! * **Blob inspection** (`inspect_blob`): a blob (one file chunk) has up to
//!   three chunk types on its CR chain — DataChunk (`0x00`), MetaChunk
//!   (`0x01`) and GcChunk (`0x02`) — plus `0x03` ECFragmentChunks on the EC
//!   chains. The MetaChunk carries the serialized [`BlobMeta`] **inline** in
//!   the chunk-engine metadata (37 bytes in the common EC case); it records
//!   that the blob was erasure-coded and how to find its fragments.
//!
//! Everything that needs a live RPC is done here, so the API handlers and the
//! HTML handlers only differ in how they render [`FileTopology`] and
//! [`BlobInspection`]. Routing snapshots and auth tokens are passed in; this
//! module never reads the config itself.
//!
//! Secrets: the storage / meta **endpoints** are used for RPCs but are not
//! part of any response structure.

use futures::future::join_all;
use hf3fs_client::{InodeLayout, NodeClient, NodeInfo, NodeType, RoutingInfo};
use serde::Serialize;
use serde_json::Value;
use utoipa::ToSchema;

use std::collections::{BTreeMap, BTreeSet, HashMap};

use crate::components::{local_state_str, public_state_str};
use crate::handlers::{parse_chunk_layout, select_chunk_layout};
use crate::state::ClusterInfo;
use crate::views::chunks::{build_chunk_id_str, parse_chunk_id};

// ---------------------------------------------------------------------------
// Chunk id / chunk type helpers
// ---------------------------------------------------------------------------

/// First byte of a plain 3FS file/blob data chunk.
pub const CHUNK_TYPE_DATA: u8 = 0x00;
/// First byte of a blob meta chunk (serialized [`BlobMeta`], always inline).
pub const CHUNK_TYPE_META: u8 = 0x01;
/// First byte of the transient GC chunk written while a blob is being encoded.
pub const CHUNK_TYPE_GC: u8 = 0x02;
/// First byte of an EC fragment chunk.
pub const CHUNK_TYPE_EC_FRAGMENT: u8 = 0x03;

/// Display name of a chunk-type prefix byte.
pub fn chunk_type_name(chunk_type: u8) -> &'static str {
    match chunk_type {
        CHUNK_TYPE_DATA => "Data",
        CHUNK_TYPE_META => "Meta",
        CHUNK_TYPE_GC => "GC",
        CHUNK_TYPE_EC_FRAGMENT => "ECFragment",
        _ => "Unknown",
    }
}

/// Decode a dash-or-plain hex chunk id into its raw bytes.
fn chunk_id_bytes(chunk_id: &str) -> Option<Vec<u8>> {
    let mut hex = String::with_capacity(32);
    for ch in chunk_id.chars() {
        if ch.is_ascii_hexdigit() {
            hex.push(ch);
        } else if ch == '-' {
            continue;
        } else {
            return None;
        }
    }
    if hex.is_empty() || !hex.len().is_multiple_of(2) {
        return None;
    }
    let mut bytes = Vec::with_capacity(hex.len() / 2);
    for i in 0..hex.len() / 2 {
        bytes.push(u8::from_str_radix(&hex[i * 2..i * 2 + 2], 16).ok()?);
    }
    Some(bytes)
}

/// Canonical `XXXXXXXX-XXXXXXXX-XXXXXXXX-XXXXXXXX` form of a byte string.
fn canonical_chunk_id(bytes: &[u8]) -> String {
    use std::fmt::Write;
    let mut raw = String::with_capacity(bytes.len() * 2 + bytes.len() / 4);
    for (i, byte) in bytes.iter().enumerate() {
        if i > 0 && i % 4 == 0 {
            raw.push('-');
        }
        write!(raw, "{byte:02X}").unwrap();
    }
    raw
}

/// True when the id is the standard 16-byte blob/file chunk id (32 hex digits).
pub fn is_standard_chunk_id(chunk_id: &str) -> bool {
    chunk_id_bytes(chunk_id).is_some_and(|bytes| bytes.len() == 16)
}

/// First byte of a standard 16-byte chunk id (the chunk type prefix).
pub fn chunk_type_of(chunk_id: &str) -> Option<u8> {
    let bytes = chunk_id_bytes(chunk_id)?;
    if bytes.len() != 16 {
        return None;
    }
    Some(bytes[0])
}

/// Rewrite a standard 16-byte chunk id with a different chunk-type prefix.
pub fn with_chunk_type(chunk_id: &str, chunk_type: u8) -> Option<String> {
    let mut bytes = chunk_id_bytes(chunk_id)?;
    if bytes.len() != 16 {
        return None;
    }
    bytes[0] = chunk_type;
    Some(canonical_chunk_id(&bytes))
}

/// Normalize any standard chunk id to the underlying blob id (DataChunk prefix).
pub fn blob_id_of(chunk_id: &str) -> Option<String> {
    with_chunk_type(chunk_id, CHUNK_TYPE_DATA)
}

/// Semantic fields of a standard 16-byte chunk id.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BlobAddress {
    /// Blob / inode id embedded in bytes 2..10 (big endian).
    pub inode_id: u64,
    /// Chunk track (layout version) in bytes 10..12.
    pub track: u16,
    /// Chunk index in bytes 12..16.
    pub chunk_index: u32,
}

/// Decode the semantic fields of a standard blob id.
pub fn blob_address(blob_id: &str) -> Option<BlobAddress> {
    let parsed = parse_chunk_id(blob_id)?;
    Some(BlobAddress {
        inode_id: parsed.inode_id?,
        track: parsed.track?,
        chunk_index: parsed.chunk_num?,
    })
}

/// The Data/Meta/GC chunk ids that belong to one blob.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct BlobChunkIds {
    pub data: String,
    pub meta: String,
    pub gc: String,
    pub ec_fragment: String,
}

impl BlobChunkIds {
    pub fn new(any_chunk_id: &str) -> Option<Self> {
        let data = blob_id_of(any_chunk_id)?;
        Some(Self {
            meta: with_chunk_type(&data, CHUNK_TYPE_META)?,
            gc: with_chunk_type(&data, CHUNK_TYPE_GC)?,
            ec_fragment: with_chunk_type(&data, CHUNK_TYPE_EC_FRAGMENT)?,
            data,
        })
    }
}

// ---------------------------------------------------------------------------
// BlobMeta — serialized into the inline MetaChunk payload
// ---------------------------------------------------------------------------

/// Decoded `blob::BlobMeta` (C++: `src/client/storage/blob/Blob.h`).
///
/// The payload uses the 3FS "serde binary" layout: a varint table length
/// followed by the fields, values little-endian and nested structs framed by
/// their own varint table length. `BlobMeta` is small enough (37 bytes for a
/// 16 MiB EC blob) that it is always stored inline in the chunk metadata.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, ToSchema)]
pub struct BlobMeta {
    /// Original (pre-EC) blob length in bytes.
    pub length: u32,
    /// Raw `EncodingType` value; see [`encoding_type_name`].
    pub encoding: u32,
    /// Human-readable encoding name (`ISA_L_RS_CAUCHY`, ...).
    #[schema(value_type = String)]
    pub encoding_name: &'static str,
    pub data_fragments: u8,
    pub parity_fragments: u8,
    pub ec_table_id: u32,
    pub ec_table_version: u32,
    /// First index of this CR group's contiguous segment in the EC chain table.
    pub ec_chain_start: u32,
    /// Raw `ChecksumType` value; see [`checksum_type_name`].
    pub checksum_type: u8,
    #[schema(value_type = String)]
    pub checksum_type_name: &'static str,
    /// Original blob checksum (3FS `ChecksumInfo.value` convention: the CRC
    /// running value before the final inversion).
    pub checksum_value: u32,
    /// MT19937-64 seed used to shuffle the EC chain order; `0` = no shuffle.
    pub shuffle_seed: u64,
}

fn encoding_type_name(value: u32) -> &'static str {
    // hf3fs::erasure_coding::EncodingType
    match value {
        0 => "JERASURE_RS_CAUCHY",
        1 => "JERASURE_RS_VAND",
        2 => "ISA_L_RS_CAUCHY",
        3 => "ISA_L_RS_VAND",
        4 => "LIBERASURECODE_RS_VAND",
        _ => "UNKNOWN",
    }
}

fn checksum_type_name(value: u8) -> &'static str {
    // hf3fs::storage::ChecksumType
    match value {
        0 => "NONE",
        1 => "CRC32C",
        2 => "CRC32",
        _ => "UNKNOWN",
    }
}

/// Minimal reader for the 3FS serde binary encoding.
struct BinaryReader<'a> {
    buf: &'a [u8],
    pos: usize,
}

impl<'a> BinaryReader<'a> {
    fn new(buf: &'a [u8]) -> Self {
        Self { buf, pos: 0 }
    }

    fn remaining(&self) -> usize {
        self.buf.len() - self.pos
    }

    fn take(&mut self, len: usize) -> Result<&'a [u8], String> {
        if self.remaining() < len {
            return Err(format!(
                "truncated blob meta: need {len} bytes, {} left",
                self.remaining()
            ));
        }
        let slice = &self.buf[self.pos..self.pos + len];
        self.pos += len;
        Ok(slice)
    }

    fn u8(&mut self) -> Result<u8, String> {
        Ok(self.take(1)?[0])
    }

    fn u32_le(&mut self) -> Result<u32, String> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }

    fn u64_le(&mut self) -> Result<u64, String> {
        Ok(u64::from_le_bytes(self.take(8)?.try_into().unwrap()))
    }

    /// Unsigned LEB128 varint (3FS `serde::Varint64`).
    fn varint(&mut self) -> Result<u64, String> {
        let mut value = 0u64;
        for shift in (0..=63).step_by(7) {
            let byte = self.u8()?;
            value |= u64::from(byte & 0x7f) << shift;
            if byte & 0x80 == 0 {
                return Ok(value);
            }
        }
        Err("varint overflows u64".to_string())
    }
}

impl BlobMeta {
    /// Decode the raw bytes stored in the MetaChunk's inline data.
    pub fn decode(bytes: &[u8]) -> Result<Self, String> {
        let mut reader = BinaryReader::new(bytes);
        let table_len = usize::try_from(reader.varint()?)
            .map_err(|_| "blob meta table length overflows usize".to_string())?;
        let table = reader.take(table_len)?;
        let mut table = BinaryReader::new(table);

        let length = table.u32_le()?;
        let encoding = table.u32_le()?;
        let data_fragments = table.u8()?;
        let parity_fragments = table.u8()?;
        let ec_table_id = table.u32_le()?;
        let ec_table_version = table.u32_le()?;
        let ec_chain_start = table.u32_le()?;

        // ChecksumInfo is a nested serde table: varint length + {type u8, value u32}.
        let checksum_len = usize::try_from(table.varint()?)
            .map_err(|_| "blob meta checksum length overflows usize".to_string())?;
        let checksum_bytes = table.take(checksum_len)?;
        let mut checksum = BinaryReader::new(checksum_bytes);
        let checksum_type = checksum.u8()?;
        let checksum_value = checksum.u32_le()?;
        if checksum.remaining() != 0 {
            return Err(format!(
                "blob meta checksum has {} trailing bytes",
                checksum.remaining()
            ));
        }

        let shuffle_seed = table.u64_le()?;
        if table.remaining() != 0 {
            return Err(format!(
                "blob meta has {} trailing bytes after shuffleSeed",
                table.remaining()
            ));
        }
        if reader.remaining() != 0 {
            return Err(format!(
                "blob meta has {} trailing bytes after its table",
                reader.remaining()
            ));
        }
        if data_fragments == 0 || parity_fragments == 0 {
            return Err(format!(
                "invalid blob meta: {data_fragments} data + {parity_fragments} parity fragments"
            ));
        }

        Ok(Self {
            length,
            encoding,
            encoding_name: encoding_type_name(encoding),
            data_fragments,
            parity_fragments,
            ec_table_id,
            ec_table_version,
            ec_chain_start,
            checksum_type,
            checksum_type_name: checksum_type_name(checksum_type),
            checksum_value,
            shuffle_seed,
        })
    }

    /// Number of EC chains (data + parity).
    pub fn total_fragments(&self) -> usize {
        usize::from(self.data_fragments) + usize::from(self.parity_fragments)
    }

    /// Padded length of one EC fragment: `align_up(length, k) / k`.
    pub fn fragment_length(&self) -> u64 {
        u64::from(self.length).div_ceil(u64::from(self.data_fragments.max(1)))
    }
}

// ---------------------------------------------------------------------------
// Routing-info placement helpers
// ---------------------------------------------------------------------------

/// Endpoint of the first service group providing `service`, normalized to HTTP.
fn service_endpoint(node: &NodeInfo, service: &str) -> Option<String> {
    node.app
        .service_groups
        .iter()
        .find(|group| group.services.iter().any(|s| s == service))
        .and_then(|group| group.endpoints.first())
        .map(|endpoint| crate::state::normalize_endpoint_pub(endpoint))
        .filter(|endpoint| !endpoint.is_empty())
}

/// First meta node with a `MetaSerde` endpoint (deterministic: lowest node id).
pub fn meta_serde_endpoint(info: &RoutingInfo) -> Option<String> {
    let mut nodes: Vec<(u32, &NodeInfo)> = info
        .nodes
        .iter()
        .filter(|(_, node)| node.node_type == NodeType::Meta)
        .map(|(key, node)| (key.parse::<u32>().unwrap_or(u32::MAX), node))
        .collect();
    nodes.sort_by_key(|(node_id, _)| *node_id);
    nodes
        .into_iter()
        .find_map(|(_, node)| service_endpoint(node, "MetaSerde"))
}

fn storage_serde_endpoint(node: &NodeInfo) -> Option<String> {
    service_endpoint(node, "StorageSerde")
}

/// Chain table membership of a chain id, when the chain is listed in one.
fn find_chain_table(info: &RoutingInfo, chain_id: u32) -> Option<(u32, u32)> {
    let needle = chain_id;
    for (table_id, versions) in &info.chain_tables {
        let Ok(table_id) = table_id.parse::<u32>() else {
            continue;
        };
        for (version, table) in versions {
            if table.chains.binary_search(&needle).is_ok() || table.chains.contains(&needle) {
                let Ok(version) = version.parse::<u32>() else {
                    continue;
                };
                return Some((table_id, version));
            }
        }
    }
    None
}

/// One target of a chain, with its node/disk placement.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct TargetPlacement {
    pub target_id: u64,
    pub node_id: u32,
    pub hostname: String,
    pub disk_index: Option<u32>,
    /// `HEAD`, `MIDDLE`, `TAIL` or `HEAD+TAIL` (single-target chain).
    #[schema(value_type = String)]
    pub role: &'static str,
    #[schema(value_type = String)]
    pub public_state: &'static str,
    #[schema(value_type = String)]
    pub local_state: &'static str,
    /// Used bytes reported by the target in routing info.
    pub used_size_bytes: u64,
    pub disabled: bool,
}

/// Topology of one chain: its targets in chain order.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChainTopology {
    pub chain_id: u32,
    pub chain_version: u32,
    /// Chain table that lists this chain, when it is currently one.
    pub chain_table_id: Option<u32>,
    pub chain_table_version: Option<u32>,
    pub targets: Vec<TargetPlacement>,
}

/// A chain target with the storage endpoint needed to query it (not exposed).
struct TargetPlan {
    target_id: u64,
    node_id: u32,
    hostname: String,
    disk_index: Option<u32>,
    role: &'static str,
    public_state: &'static str,
    local_state: &'static str,
    used_size_bytes: u64,
    disabled: bool,
    endpoint: Option<String>,
}

fn replica_role(index: usize, total: usize) -> &'static str {
    if total <= 1 {
        "HEAD+TAIL"
    } else if index == 0 {
        "HEAD"
    } else if index + 1 == total {
        "TAIL"
    } else {
        "MIDDLE"
    }
}

fn chain_target_plans(info: &RoutingInfo, chain_id: u32) -> Result<Vec<TargetPlan>, String> {
    let chain = info
        .chains
        .get(&chain_id.to_string())
        .ok_or_else(|| format!("chain {chain_id} is not in the current routing info"))?;
    let total = chain.targets.len();
    let mut plans = Vec::with_capacity(total);
    for (index, chain_target) in chain.targets.iter().enumerate() {
        let target = info
            .targets
            .get(&chain_target.target_id.to_string())
            .ok_or_else(|| {
                format!(
                    "target {} is not in the routing info",
                    chain_target.target_id
                )
            })?;
        let node_id = target
            .node_id
            .ok_or_else(|| format!("target {} has no node id", chain_target.target_id))?;
        let node = info
            .nodes
            .get(&node_id.to_string())
            .ok_or_else(|| format!("node {node_id} is not in the routing info"))?;
        plans.push(TargetPlan {
            target_id: chain_target.target_id,
            node_id,
            hostname: node.app.hostname.clone(),
            disk_index: target.disk_index,
            role: replica_role(index, total),
            public_state: public_state_str(&chain_target.public_state),
            local_state: local_state_str(&target.local_state),
            used_size_bytes: target.used_size,
            disabled: target.disabled,
            endpoint: storage_serde_endpoint(node),
        });
    }
    Ok(plans)
}

/// Build the routing-only topology (no RPC) of a chain.
pub fn chain_topology(info: &RoutingInfo, chain_id: u32) -> Result<ChainTopology, String> {
    let plans = chain_target_plans(info, chain_id)?;
    let chain = info
        .chains
        .get(&chain_id.to_string())
        .ok_or_else(|| format!("chain {chain_id} is not in the current routing info"))?;
    let (table_id, table_version) = find_chain_table(info, chain_id)
        .map(|(a, b)| (Some(a), Some(b)))
        .unwrap_or((None, None));
    Ok(ChainTopology {
        chain_id,
        chain_version: chain.chain_version,
        chain_table_id: table_id,
        chain_table_version: table_version,
        targets: plans
            .into_iter()
            .map(|plan| TargetPlacement {
                target_id: plan.target_id,
                node_id: plan.node_id,
                hostname: plan.hostname,
                disk_index: plan.disk_index,
                role: plan.role,
                public_state: plan.public_state,
                local_state: plan.local_state,
                used_size_bytes: plan.used_size_bytes,
                disabled: plan.disabled,
            })
            .collect(),
    })
}

// ---------------------------------------------------------------------------
// Live chunk probe (one chunk id on one chain, one RPC per replica)
// ---------------------------------------------------------------------------

/// Decoded result of one replica's `StorageSerde/queryChunk`.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChunkReplica {
    pub target_id: u64,
    pub node_id: u32,
    pub hostname: String,
    pub disk_index: Option<u32>,
    #[schema(value_type = String)]
    pub role: &'static str,
    #[schema(value_type = String)]
    pub public_state: &'static str,
    #[schema(value_type = String)]
    pub local_state: &'static str,
    /// RPC error, if any (never turns the whole request into a failure).
    pub error: Option<String>,
    /// Whether this replica has chunk metadata.
    pub present: bool,
    pub size_bytes: Option<u64>,
    pub chunk_state: Option<String>,
    pub commit_ver: Option<u64>,
    pub update_ver: Option<u64>,
    pub chain_ver: Option<u64>,
    pub checksum_type: Option<String>,
    pub checksum_value: Option<u64>,
    pub etag: Option<String>,
    pub timestamp: Option<String>,
    pub access_count: Option<u64>,
    /// Inline chunk payload (MetaChunk), Base64 as returned by the server.
    pub inline_data_base64: Option<String>,
    /// Decoded inline payload size, when present.
    pub inline_data_bytes: Option<usize>,
}

/// One chunk id queried across all replicas of one chain.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChunkProbe {
    pub chunk_id: String,
    /// `Data`, `Meta`, `GC` or `ECFragment`.
    #[schema(value_type = String)]
    pub kind: &'static str,
    pub chain_id: u32,
    pub replicas: Vec<ChunkReplica>,
}

impl ChunkProbe {
    /// True when at least one replica holds this chunk.
    pub fn present(&self) -> bool {
        self.replicas.iter().any(|replica| replica.present)
    }

    /// First replica with metadata (the chunk size / versions are identical
    /// across replicas; only the physical target differs).
    pub fn first_present(&self) -> Option<&ChunkReplica> {
        self.replicas.iter().find(|replica| replica.present)
    }

    pub fn size_bytes(&self) -> Option<u64> {
        self.first_present().and_then(|replica| replica.size_bytes)
    }
}

/// Parse a `Result<ChunkMeta>` envelope returned by `queryChunk`.
///
/// Success is `{"value": {...}}`, failure is `{"error": {"code": N, ...}}`.
fn parse_chunk_meta(meta: &Option<Value>) -> ParsedChunkMeta {
    let Some(meta) = meta else {
        return ParsedChunkMeta::missing("no metadata in the RPC response");
    };
    if let Some(value) = meta.get("value") {
        return ParsedChunkMeta {
            present: true,
            error: None,
            size: value.get("size").and_then(Value::as_u64),
            chunk_state: value.get("chunkState").map(json_scalar),
            commit_ver: value.get("commitVer").and_then(Value::as_u64),
            update_ver: value.get("updateVer").and_then(Value::as_u64),
            chain_ver: value.get("chainVer").and_then(Value::as_u64),
            checksum_type: value.get("checksumType").map(json_scalar),
            checksum_value: value.get("checksumValue").and_then(Value::as_u64),
            etag: value
                .get("etag")
                .and_then(Value::as_str)
                .map(str::to_string),
            timestamp: value.get("timestamp").map(json_scalar),
            access_count: value.get("accessCount").and_then(Value::as_u64),
            inline_data_base64: value
                .get("inlineData")
                .and_then(Value::as_str)
                .filter(|data| !data.is_empty())
                .map(str::to_string),
        };
    }
    let error = meta.get("error");
    let error_type = error
        .and_then(|e| e.get("type"))
        .and_then(Value::as_str)
        .unwrap_or("Unknown");
    let code = error
        .and_then(|e| e.get("code"))
        .and_then(Value::as_u64)
        .unwrap_or(0);
    ParsedChunkMeta::missing(format!("{error_type} (code {code})"))
}

fn json_scalar(value: &Value) -> String {
    match value {
        Value::String(s) => s.clone(),
        other => other.to_string(),
    }
}

struct ParsedChunkMeta {
    present: bool,
    error: Option<String>,
    size: Option<u64>,
    chunk_state: Option<String>,
    commit_ver: Option<u64>,
    update_ver: Option<u64>,
    chain_ver: Option<u64>,
    checksum_type: Option<String>,
    checksum_value: Option<u64>,
    etag: Option<String>,
    timestamp: Option<String>,
    access_count: Option<u64>,
    inline_data_base64: Option<String>,
}

impl ParsedChunkMeta {
    fn missing(error: impl Into<String>) -> Self {
        Self {
            present: false,
            error: Some(error.into()),
            size: None,
            chunk_state: None,
            commit_ver: None,
            update_ver: None,
            chain_ver: None,
            checksum_type: None,
            checksum_value: None,
            etag: None,
            timestamp: None,
            access_count: None,
            inline_data_base64: None,
        }
    }
}

fn decode_base64_len(encoded: &str) -> Option<usize> {
    use base64::Engine;
    base64::engine::general_purpose::STANDARD
        .decode(encoded)
        .ok()
        .map(|bytes| bytes.len())
}

/// Query one chunk id across every target of its chain.
pub async fn probe_chain_chunk(
    http: &reqwest::Client,
    auth_token: &str,
    info: &RoutingInfo,
    chain_id: u32,
    chunk_id: &str,
) -> ChunkProbe {
    let kind = chunk_type_of(chunk_id)
        .map(chunk_type_name)
        .unwrap_or("Unknown");
    let plans = match chain_target_plans(info, chain_id) {
        Ok(plans) => plans,
        Err(error) => {
            return ChunkProbe {
                chunk_id: chunk_id.to_string(),
                kind,
                chain_id,
                replicas: Vec::new(),
                // The error is surfaced through the chain topology endpoint
                // instead; replicate it on each role for the UI.
            }
            .with_chain_error(error);
        }
    };

    let responses = join_all(plans.iter().map(|plan| {
        let endpoint = plan.endpoint.clone();
        let http = http.clone();
        let auth_token = auth_token.to_string();
        let chunk_id = chunk_id.to_string();
        async move {
            let Some(endpoint) = endpoint else {
                return Err("node has no StorageSerde endpoint".to_string());
            };
            let client = NodeClient::with_shared_http(http, endpoint).with_auth(auth_token);
            client
                .query_chunk(chain_id, &chunk_id)
                .await
                .map_err(|error| error.to_string())
        }
    }))
    .await;

    let replicas = plans
        .into_iter()
        .zip(responses)
        .map(|(plan, response)| {
            let parsed = match response {
                Ok(rsp) => parse_chunk_meta(&rsp.meta),
                Err(error) => ParsedChunkMeta::missing(error),
            };
            let inline_data_bytes = parsed
                .inline_data_base64
                .as_deref()
                .and_then(decode_base64_len);
            ChunkReplica {
                target_id: plan.target_id,
                node_id: plan.node_id,
                hostname: plan.hostname,
                disk_index: plan.disk_index,
                role: plan.role,
                public_state: plan.public_state,
                local_state: plan.local_state,
                error: parsed.error,
                present: parsed.present,
                size_bytes: parsed.size,
                chunk_state: parsed.chunk_state,
                commit_ver: parsed.commit_ver,
                update_ver: parsed.update_ver,
                chain_ver: parsed.chain_ver,
                checksum_type: parsed.checksum_type,
                checksum_value: parsed.checksum_value,
                etag: parsed.etag,
                timestamp: parsed.timestamp,
                access_count: parsed.access_count,
                inline_data_base64: parsed.inline_data_base64,
                inline_data_bytes,
            }
        })
        .collect();
    ChunkProbe {
        chunk_id: chunk_id.to_string(),
        kind,
        chain_id,
        replicas,
    }
}

impl ChunkProbe {
    fn with_chain_error(mut self, error: String) -> Self {
        self.replicas = vec![ChunkReplica {
            target_id: 0,
            node_id: 0,
            hostname: String::new(),
            disk_index: None,
            role: "—",
            public_state: "—",
            local_state: "—",
            error: Some(error),
            present: false,
            size_bytes: None,
            chunk_state: None,
            commit_ver: None,
            update_ver: None,
            chain_ver: None,
            checksum_type: None,
            checksum_value: None,
            etag: None,
            timestamp: None,
            access_count: None,
            inline_data_base64: None,
            inline_data_bytes: None,
        }];
        self
    }
}

// ---------------------------------------------------------------------------
// EC placement
// ---------------------------------------------------------------------------

/// EC chain layout and per-fragment chunk state of one EC blob.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct EcTopology {
    pub ec_table_id: u32,
    pub ec_table_version: u32,
    pub data_fragments: u8,
    pub parity_fragments: u8,
    /// Padded bytes per fragment (`align_up(length, k) / k`).
    pub fragment_length_bytes: u64,
    /// MT19937-64 chain-order shuffle seed recorded in the blob meta.
    pub shuffle_seed: u64,
    /// One entry per fragment, in fragment-index order.
    pub fragments: Vec<EcFragment>,
}

/// One EC fragment: its logical index and the chain/targets holding it.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct EcFragment {
    pub fragment_index: u32,
    /// `Data` for `index < data_fragments`, `Parity` otherwise.
    #[schema(value_type = String)]
    pub kind: &'static str,
    pub chain_id: u32,
    pub chain: ChainTopology,
    pub chunk: ChunkProbe,
}

/// Resolve the EC chain ids of a blob's fragments from its blob meta.
///
/// Mirrors `blob::BlobMeta::ecChains` (C++): take the contiguous segment
/// `[ec_chain_start, ec_chain_start + k + m)` of the EC chain table (modulo its
/// length), then apply the same MT19937-64 shuffle the writer used when
/// `shuffle_seed != 0`.
pub fn ec_fragment_chain_ids(info: &RoutingInfo, meta: &BlobMeta) -> Result<Vec<u32>, String> {
    let count = meta.total_fragments();
    if count == 0 {
        return Err("blob meta has no EC fragments".to_string());
    }
    let table = info
        .chain_tables
        .get(&meta.ec_table_id.to_string())
        .and_then(|versions| versions.get(&meta.ec_table_version.to_string()))
        .ok_or_else(|| {
            format!(
                "EC chain table {} version {} is not in the routing info",
                meta.ec_table_id, meta.ec_table_version
            )
        })?;
    if table.chains.is_empty() {
        return Err(format!(
            "EC chain table {} version {} is empty",
            meta.ec_table_id, meta.ec_table_version
        ));
    }
    let start = usize::try_from(meta.ec_chain_start).unwrap_or(usize::MAX);
    let mut chains: Vec<u32> = (0..count)
        .map(|index| table.chains[(start + index) % table.chains.len()])
        .collect();
    if meta.shuffle_seed != 0 {
        let mut order: Vec<usize> = (0..count).collect();
        hf3fs_client::shuffle::gcc10_shuffle(&mut order, meta.shuffle_seed);
        chains = order.into_iter().map(|index| chains[index]).collect();
    }
    Ok(chains)
}

/// Mapping information for the CR↔EC table pair of a blob (routing info).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct EcMapping {
    pub mapping_id: u32,
    pub cr_chain_table_id: u32,
    pub cr_chain_table_version: u32,
    pub ec_chain_table_id: u32,
    pub ec_chain_table_version: u32,
    pub cr_group_size: u32,
    pub encoding: String,
    pub data_fragments: u32,
    pub parity_fragments: u32,
}

fn ec_mapping_for(info: &RoutingInfo, meta: &BlobMeta) -> Option<EcMapping> {
    info.cr_ec_mappings
        .values()
        .find(|mapping| {
            mapping.ec_chain_table_id == meta.ec_table_id
                && mapping.ec_chain_table_version == meta.ec_table_version
        })
        .map(|mapping| EcMapping {
            mapping_id: mapping.cr_ec_mapping_id,
            cr_chain_table_id: mapping.cr_chain_table_id,
            cr_chain_table_version: mapping.cr_chain_table_version,
            ec_chain_table_id: mapping.ec_chain_table_id,
            ec_chain_table_version: mapping.ec_chain_table_version,
            cr_group_size: mapping.cr_group_size,
            encoding: crate::components::encoding_type_str(&mapping.encoding_args.encoding_type)
                .to_string(),
            data_fragments: mapping.encoding_args.data_fragments,
            parity_fragments: mapping.encoding_args.parity_fragments,
        })
}

// ---------------------------------------------------------------------------
// Blob inspection (CR / EC / encoding states)
// ---------------------------------------------------------------------------

/// Logical state of a blob on its CR chain.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, ToSchema)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
pub enum BlobState {
    /// Only the DataChunk exists: the blob is stored with replication.
    Cr,
    /// Only the MetaChunk exists: the blob was erasure-coded.
    Ec,
    /// A GcChunk exists: an encode/GC transition is in flight.
    Encoding,
    /// None of Data/Meta/GC exists on the CR chain.
    Absent,
    /// Some probes failed with a non-"not found" error; state is unknown.
    Unknown,
}

impl BlobState {
    pub fn label(self) -> &'static str {
        match self {
            Self::Cr => "CR (replicated)",
            Self::Ec => "EC (erasure coded)",
            Self::Encoding => "ENCODING",
            Self::Absent => "ABSENT",
            Self::Unknown => "UNKNOWN",
        }
    }
}

/// Full blob inspection result.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct BlobInspection {
    pub blob_id: String,
    pub chunk_ids: BlobChunkIds,
    pub state: BlobState,
    #[schema(value_type = String)]
    pub state_label: &'static str,
    /// The blob's CR chain (where Data/Meta/GC chunks live).
    pub chain: ChainTopology,
    pub data: ChunkProbe,
    pub meta: ChunkProbe,
    pub gc: ChunkProbe,
    /// Decoded MetaChunk payload (only in EC / during-encode states).
    pub blob_meta: Option<BlobMeta>,
    /// Why the meta chunk payload could not be decoded, when it exists.
    pub blob_meta_error: Option<String>,
    /// CR↔EC mapping of the blob's EC table pair, when known.
    pub ec_mapping: Option<EcMapping>,
    /// EC fragment placement (only when the blob meta decoded).
    pub ec: Option<EcTopology>,
    /// Why EC fragments could not be resolved.
    pub ec_error: Option<String>,
}

fn blob_state(data: &ChunkProbe, meta: &ChunkProbe, gc: &ChunkProbe) -> BlobState {
    // Data and Meta are mutually exclusive by the CR↔EC transition protocol,
    // but a stale/inconsistent replica pair may report both: keep EC as the
    // effective state because readers prefer the MetaChunk.
    if meta.present() {
        BlobState::Ec
    } else if data.present() {
        BlobState::Cr
    } else if gc.present() {
        BlobState::Encoding
    } else {
        let any_error = [data, meta, gc]
            .into_iter()
            .flat_map(|probe| probe.replicas.iter())
            .any(|replica| {
                replica
                    .error
                    .as_deref()
                    .is_some_and(|error| !error.contains("ChunkMetadataNotFound"))
            });
        if any_error {
            BlobState::Unknown
        } else {
            BlobState::Absent
        }
    }
}

fn blob_meta_from_probe(meta_chunk: &ChunkProbe) -> (Option<BlobMeta>, Option<String>) {
    let Some(replica) = meta_chunk.first_present() else {
        return (None, None);
    };
    let Some(encoded) = replica.inline_data_base64.as_deref() else {
        return (
            None,
            Some("MetaChunk is not inline; no payload was returned".to_string()),
        );
    };
    use base64::Engine;
    let bytes = match base64::engine::general_purpose::STANDARD.decode(encoded) {
        Ok(bytes) => bytes,
        Err(error) => {
            return (
                None,
                Some(format!("invalid Base64 inline payload: {error}")),
            )
        }
    };
    match BlobMeta::decode(&bytes) {
        Ok(meta) => (Some(meta), None),
        Err(error) => (None, Some(error)),
    }
}

/// Inspect a blob's chunk types, decoded blob meta and EC fragment placement.
///
/// `chain_id` must be the blob's CR chain (resolved by the caller).
pub async fn inspect_blob(
    http: &reqwest::Client,
    auth_token: &str,
    info: &RoutingInfo,
    chain_id: u32,
    blob_id_input: &str,
) -> Result<BlobInspection, String> {
    let chunk_ids = BlobChunkIds::new(blob_id_input)
        .ok_or_else(|| format!("invalid blob id '{blob_id_input}': expected a 16-byte chunk id"))?;
    let chain = chain_topology(info, chain_id)?;

    let (data, meta, gc) = futures::join!(
        probe_chain_chunk(http, auth_token, info, chain_id, &chunk_ids.data),
        probe_chain_chunk(http, auth_token, info, chain_id, &chunk_ids.meta),
        probe_chain_chunk(http, auth_token, info, chain_id, &chunk_ids.gc),
    );

    let state = blob_state(&data, &meta, &gc);
    let (blob_meta, blob_meta_error) = if state == BlobState::Ec || state == BlobState::Encoding {
        blob_meta_from_probe(&meta)
    } else {
        (None, None)
    };

    let mut ec_mapping = None;
    let mut ec = None;
    let mut ec_error = None;
    if let Some(meta) = &blob_meta {
        ec_mapping = ec_mapping_for(info, meta);
        match ec_fragment_chain_ids(info, meta) {
            Ok(fragment_chains) => {
                let fragment_length = meta.fragment_length();
                let k = u32::from(meta.data_fragments);
                let fragment_id = &chunk_ids.ec_fragment;
                let fragment_chains: Vec<(u32, u32, &'static str)> = fragment_chains
                    .into_iter()
                    .enumerate()
                    .map(|(index, chain_id)| {
                        (
                            u32::try_from(index).unwrap_or(u32::MAX),
                            chain_id,
                            if u32::try_from(index).unwrap_or(u32::MAX) < k {
                                "Data"
                            } else {
                                "Parity"
                            },
                        )
                    })
                    .collect();
                let topologies: Vec<Result<ChainTopology, String>> = fragment_chains
                    .iter()
                    .map(|(_, chain_id, _)| chain_topology(info, *chain_id))
                    .collect();
                let probes = join_all(fragment_chains.iter().map(|(_, chain_id, _)| {
                    probe_chain_chunk(http, auth_token, info, *chain_id, fragment_id)
                }))
                .await;
                let mut fragments = Vec::with_capacity(probes.len());
                for (((index, chain_id, kind), topology), chunk) in
                    fragment_chains.into_iter().zip(topologies).zip(probes)
                {
                    let chain = match topology {
                        Ok(chain) => chain,
                        Err(error) => {
                            ec_error.get_or_insert(error);
                            continue;
                        }
                    };
                    fragments.push(EcFragment {
                        fragment_index: index,
                        kind,
                        chain_id,
                        chain,
                        chunk,
                    });
                }
                ec = Some(EcTopology {
                    ec_table_id: meta.ec_table_id,
                    ec_table_version: meta.ec_table_version,
                    data_fragments: meta.data_fragments,
                    parity_fragments: meta.parity_fragments,
                    fragment_length_bytes: fragment_length,
                    shuffle_seed: meta.shuffle_seed,
                    fragments,
                });
            }
            Err(error) => ec_error = Some(error),
        }
    }

    Ok(BlobInspection {
        blob_id: chunk_ids.data.clone(),
        chunk_ids,
        state,
        state_label: state.label(),
        chain,
        data,
        meta,
        gc,
        blob_meta,
        blob_meta_error,
        ec_mapping,
        ec,
        ec_error,
    })
}

// ---------------------------------------------------------------------------
// File topology
// ---------------------------------------------------------------------------

/// One immutable inode layout (`layout` / `secondaryLayout` of a file).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct LayoutInfo {
    pub version: u64,
    pub table_id: u32,
    pub table_version: u32,
    pub chunk_size_bytes: u64,
    pub stripe_size: u32,
    pub stripe_quota_chunks: u8,
    pub stripe_growth_factor: u8,
    /// `ChainRange`, `ChainList` or `Empty` (`chains.type` of the layout).
    pub chains_kind: String,
    pub primary: bool,
    pub selected: bool,
}

impl LayoutInfo {
    fn from_value(layout: &Value, primary: bool, selected: bool) -> Self {
        Self {
            version: layout.get("version").and_then(Value::as_u64).unwrap_or(0),
            table_id: layout.get("tableId").and_then(Value::as_u64).unwrap_or(0) as u32,
            table_version: layout
                .get("tableVersion")
                .and_then(Value::as_u64)
                .unwrap_or(0) as u32,
            chunk_size_bytes: layout.get("chunkSize").and_then(Value::as_u64).unwrap_or(0),
            stripe_size: layout
                .get("stripeSize")
                .and_then(Value::as_u64)
                .unwrap_or(0) as u32,
            stripe_quota_chunks: layout
                .get("stripeQuotaChunks")
                .and_then(Value::as_u64)
                .unwrap_or(0) as u8,
            stripe_growth_factor: layout
                .get("stripeGrowthFactor")
                .and_then(Value::as_u64)
                .unwrap_or(0) as u8,
            chains_kind: layout
                .get("chains")
                .and_then(|chains| chains.get("type"))
                .and_then(Value::as_str)
                .unwrap_or("Empty")
                .to_string(),
            primary,
            selected,
        }
    }
}

/// Normalize a user-supplied file path to the cluster's meta namespace.
///
/// Accepts either a meta path (`/namespace/private/f`) or a full FUSE mount path
/// (`/<deployment>/<cluster-dir>/...`). For mount paths the first two
/// components (deployment and cluster directory) are dropped; a leading
/// virtual-root component (`3fs-virt`, the full-root mount) is dropped too,
/// e.g.:
///
/// * `/example/test-cluster/user/file` → `/user/file`
/// * `/example/test-cluster/3fs-virt/user/file` → `/user/file`
/// * `/example/test-cluster/3fs-virt` → `/`
pub fn rewrite_mount_path(path: &str, clusters: &[ClusterInfo]) -> String {
    if !crate::mount_path::is_mount_path(path, clusters) {
        return path.to_string();
    }
    let parts: Vec<&str> = path.splitn(4, '/').collect();
    match parts.as_slice() {
        // Incomplete path: pass through unchanged.
        [_, _] => path.to_string(),
        // `/<deployment>/<cluster-dir>` is the cluster root.
        [_, _, _] => "/".to_string(),
        [_, _, _, rest] => {
            let rest = *rest;
            if rest == "3fs-virt" {
                return "/".to_string();
            }
            let rest = rest.strip_prefix("3fs-virt/").unwrap_or(rest);
            format!("/{rest}")
        }
        _ => path.to_string(),
    }
}

/// File metadata relevant to chunk mapping.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct FileMetadata {
    pub inode_id: u64,
    /// `File`, `Directory`, `Symlink`, ...
    pub file_type: String,
    pub length_bytes: Option<u64>,
    pub physical_size_bytes: Option<u64>,
    pub truncate_version: Option<u64>,
    /// `dynStripe` (0 = dynamic stripe size disabled).
    pub dyn_stripe: u32,
    /// `File::Flags` decoded to names (`has_hole`, `lazy_eof`).
    pub flags: Vec<String>,
    /// All immutable layouts of the file, primary first.
    pub layouts: Vec<LayoutInfo>,
}

/// File-level chunk → chain → node/disk distribution for one immutable layout.
///
/// Built from exactly one live meta `stat` plus the cached routing info: there
/// are no storage RPCs, so the page is fast even for huge files. The mapping is
/// exact for the whole file: chunks are counted per layout stripe slot
/// (`InodeLayout::chain_slot`), slots are mapped to CR chain ids through the
/// layout's `chains` descriptor and the chain table, and the chain targets are
/// aggregated per node and disk.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct FileDistribution {
    pub path: String,
    /// Effective chunk track (layout version).
    pub track: u16,
    pub inode: FileMetadata,
    /// The layout selected by the track (used for the whole-file mapping).
    pub layout: LayoutInfo,
    pub chunk_size_bytes: u64,
    /// Number of chunks the file spans (`ceil(length / chunkSize)`; 0 when empty).
    pub total_chunks: u64,
    pub total_bytes: u64,
    /// Chain table the layout maps into.
    pub chain_table_id: u32,
    pub chain_table_version: u32,
    pub chain_table_chain_count: usize,
    /// Layout `chains` descriptor: `ChainRange`, `ChainList` or `Empty`.
    pub chains_kind: String,
    pub chains_base_index: Option<usize>,
    pub chains_seed: Option<u64>,
    /// Chain id for every layout stripe slot (index = slot).
    pub slot_chains: Vec<u32>,
    /// Number of file chunks mapped to every stripe slot (index = slot).
    pub slot_chunk_counts: Vec<u64>,
    /// Distinct CR chains the file's chunks land on, in first-slot order.
    pub cr_chains: Vec<FileChain>,
    /// EC fragment placement frequency per (node, disk), derived from the
    /// layout's CR→EC mapping and the routing info (no live probes).
    pub ec_placement: Option<EcPlacementStats>,
    /// Chunk/blob at the optional requested byte offset (for drill-down).
    pub offset_chunk: Option<OffsetChunk>,
    /// Non-fatal notes (`file is empty`, ...).
    pub notes: Vec<String>,
}

/// One distinct CR chain used by the file's chunks.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct FileChain {
    pub chain_id: u32,
    pub chain_version: u32,
    pub chain_table_id: Option<u32>,
    pub chain_table_version: Option<u32>,
    /// Layout stripe slots mapped to this chain.
    pub slots: Vec<usize>,
    pub chunk_count: u64,
    pub bytes: u64,
    pub first_chunk: Option<u64>,
    pub last_chunk: Option<u64>,
    pub targets: Vec<TargetPlacement>,
}

/// EC fragment placement frequency across (node, disk), derived from the
/// layout's CR→EC mapping. Each file chunk produces one fragment per EC chain
/// of its CR group (`k + m`), so the per-(node, disk) count is the number of
/// fragment chunks this file would place there.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct EcPlacementStats {
    pub cr_chain_table_id: u32,
    pub cr_chain_table_version: u32,
    pub ec_chain_table_id: u32,
    pub ec_chain_table_version: u32,
    pub cr_group_size: u32,
    pub data_fragments: u32,
    pub parity_fragments: u32,
    /// File chunks × (k + m): total fragments this file produces.
    pub total_fragment_chunks: u64,
    /// (node, disk) frequencies, highest fragment count first.
    pub nodes: Vec<EcNodeDiskFrequency>,
}

/// Fragment-chunk frequency of one (node, disk).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct EcNodeDiskFrequency {
    pub node_id: u32,
    pub hostname: String,
    pub disk_index: Option<u32>,
    /// Number of this file's fragment chunks placed on the disk.
    pub fragment_chunks: u64,
    /// Distinct EC chains of this file that have a target on the disk.
    pub ec_chain_count: usize,
    pub ec_chain_ids: Vec<u32>,
    pub target_ids: Vec<u64>,
    pub public_states: Vec<String>,
    pub local_states: Vec<String>,
}

/// Chunk/blob identity at one byte offset (the drill-down entry point).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct OffsetChunk {
    pub offset: u64,
    pub offset_in_chunk: u64,
    pub chunk_index: u32,
    pub chunk_id: String,
    pub blob_id: String,
    pub chain_id: u32,
    pub chain_version: u32,
    pub chain_table_id: Option<u32>,
    pub chain_table_version: Option<u32>,
    pub targets: Vec<TargetPlacement>,
}

/// Stat a path through the meta service and return the raw inode `Value`.
async fn stat_path(
    http: &reqwest::Client,
    auth_token: &str,
    meta_token: &str,
    meta_endpoint: &str,
    path: &str,
) -> Result<Value, String> {
    let client = NodeClient::with_shared_http(http.clone(), meta_endpoint.to_string())
        .with_auth(auth_token.to_string());
    let rsp = client
        .stat_by_path(path, meta_token)
        .await
        .map_err(|error| format!("meta stat for '{path}' failed: {error}"))?;
    rsp.get("stat")
        .cloned()
        .ok_or_else(|| format!("meta stat for '{path}' returned no inode"))
}

fn file_value(inode: &Value) -> &Value {
    inode
        .get("type")
        .and_then(|node_type| node_type.get("value"))
        .unwrap_or(inode)
}

fn inode_type_name(inode: &Value) -> String {
    inode
        .get("type")
        .and_then(|node_type| node_type.get("type"))
        .and_then(Value::as_str)
        .unwrap_or("Unknown")
        .to_string()
}

/// `File::Flags` bit names (see fbs/meta/Schema.h).
fn file_flags(file: &Value) -> Vec<String> {
    let raw = file.get("flags").and_then(Value::as_u64).unwrap_or(0);
    let mut flags = Vec::new();
    if raw & 1 != 0 {
        flags.push("has_hole".to_string());
    }
    if raw & 2 != 0 {
        flags.push("lazy_eof".to_string());
    }
    flags
}

fn inode_id_from_stat(inode: &Value) -> Option<u64> {
    match inode.get("id")? {
        Value::String(raw) => u64::from_str_radix(raw.trim_start_matches("0x"), 16).ok(),
        Value::Number(number) => number.as_u64(),
        _ => None,
    }
}

/// Resolve the chain of a chunk from its layout's chain descriptor and table.
pub fn resolve_chain_from_layout(
    info: &RoutingInfo,
    layout: &Value,
    decoded: &InodeLayout,
    slot: usize,
) -> Result<u32, String> {
    let table_id = decoded.table_id;
    let stripe_size = decoded.stripe_size as usize;
    let table_version = decoded.table_version;
    let unresolved = || {
        format!(
            "could not resolve chain from chain table {table_id} version {table_version} stripe {slot}"
        )
    };
    let table = info
        .chain_tables
        .get(&table_id.to_string())
        .and_then(|versions| {
            versions
                .get(&table_version.to_string())
                .or_else(|| crate::components::get_latest_chain_table(versions))
        })
        .ok_or_else(unresolved)?;
    let chains_json = layout.get("chains");
    let chain_index: usize = match chains_json {
        Some(chains) if chains.get("type").and_then(Value::as_str) == Some("ChainRange") => {
            let value = chains.get("value");
            let base = value
                .and_then(|v| v.get("baseIndex"))
                .and_then(Value::as_u64)
                .unwrap_or(0) as usize;
            let seed = value
                .and_then(|v| v.get("seed"))
                .and_then(|v| v.as_u64().or_else(|| v.as_i64().map(|n| n as u64)))
                .unwrap_or(0);
            hf3fs_client::expand_chain_range(base, stripe_size, seed)
                .get(slot)
                .copied()
                .unwrap_or(0)
        }
        Some(chains) if chains.get("type").and_then(Value::as_str) == Some("ChainList") => chains
            .get("value")
            .and_then(|v| v.get("chainIndexes"))
            .and_then(Value::as_array)
            .and_then(|indexes| indexes.get(slot))
            .and_then(Value::as_u64)
            .unwrap_or(0)
            as usize,
        _ => 0,
    };
    if chain_index == 0 || table.chains.is_empty() {
        return Err(unresolved());
    }
    let index = (chain_index - 1) % table.chains.len();
    Ok(table.chains[index])
}

/// Resolve the CR chain of a blob from its embedded inode id / track / index.
async fn resolve_blob_chain(
    http: &reqwest::Client,
    auth_token: &str,
    meta_token: &str,
    info: &RoutingInfo,
    blob_id: &str,
) -> Result<u32, String> {
    let address = blob_address(blob_id).ok_or_else(|| {
        format!("blob id '{blob_id}' does not encode an inode id / track / chunk index")
    })?;
    let meta_endpoint = meta_serde_endpoint(info)
        .ok_or_else(|| "no meta node with a MetaSerde endpoint in the routing info".to_string())?;
    let client =
        NodeClient::with_shared_http(http.clone(), meta_endpoint).with_auth(auth_token.to_string());
    let rsp = client
        .batch_stat(vec![address.inode_id], meta_token)
        .await
        .map_err(|error| {
            format!(
                "meta batchStat for inode {} failed: {error}",
                address.inode_id
            )
        })?;
    let inode = rsp
        .inodes
        .first()
        .cloned()
        .flatten()
        .ok_or_else(|| format!("inode {} not found in meta", address.inode_id))?;
    let file = file_value(&inode);
    let layout = select_chunk_layout(file, address.track)?;
    let (decoded, slot) = parse_chunk_layout(layout, u64::from(address.chunk_index))?;
    resolve_chain_from_layout(info, layout, &decoded, slot)
}

/// Chunk/byte counts per layout stripe slot, exact for the whole file.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
struct SlotStats {
    chunks: u64,
    bytes: u64,
    first_chunk: Option<u64>,
    last_chunk: Option<u64>,
}

/// The chain table a layout maps into (exact version, else the latest one).
fn layout_chain_table<'a>(
    info: &'a RoutingInfo,
    decoded: &InodeLayout,
) -> Result<&'a hf3fs_client::ChainTable, String> {
    info.chain_tables
        .get(&decoded.table_id.to_string())
        .and_then(|versions| {
            versions
                .get(&decoded.table_version.to_string())
                .or_else(|| crate::components::get_latest_chain_table(versions))
        })
        .ok_or_else(|| {
            format!(
                "chain table {} version {} is not in the routing info",
                decoded.table_id, decoded.table_version
            )
        })
}

/// Layout `chains` descriptor: kind plus (ChainRange) base index / shuffle seed.
fn layout_chain_descriptor(layout: &Value) -> (String, Option<usize>, Option<u64>) {
    let chains = layout.get("chains");
    let kind = chains
        .and_then(|chains| chains.get("type"))
        .and_then(Value::as_str)
        .unwrap_or("Empty")
        .to_string();
    if kind != "ChainRange" {
        return (kind, None, None);
    }
    let value = chains.and_then(|chains| chains.get("value"));
    let base = value
        .and_then(|value| value.get("baseIndex"))
        .and_then(Value::as_u64)
        .map(|base| base as usize);
    let seed = value
        .and_then(|value| value.get("seed"))
        .and_then(|seed| seed.as_u64().or_else(|| seed.as_i64().map(|n| n as u64)));
    (kind, base, seed)
}

/// Resolve the chain id of every layout stripe slot.
pub fn layout_slot_chain_ids(
    info: &RoutingInfo,
    layout: &Value,
    decoded: &InodeLayout,
) -> Result<Vec<u32>, String> {
    let table = layout_chain_table(info, decoded)?;
    if table.chains.is_empty() {
        return Err(format!(
            "chain table {} version {} has no chains",
            decoded.table_id, decoded.table_version
        ));
    }
    let stripe_size = decoded.stripe_size as usize;
    let (kind, base, seed) = layout_chain_descriptor(layout);
    let indexes: Vec<usize> = match kind.as_str() {
        "ChainRange" => {
            let base = base.ok_or_else(|| "ChainRange layout has no baseIndex".to_string())?;
            hf3fs_client::expand_chain_range(base, stripe_size, seed.unwrap_or(0))
        }
        "ChainList" => layout
            .get("chains")
            .and_then(|chains| chains.get("value"))
            .and_then(|value| value.get("chainIndexes"))
            .and_then(Value::as_array)
            .map(|indexes| {
                indexes
                    .iter()
                    .filter_map(Value::as_u64)
                    .map(|index| index as usize)
                    .collect()
            })
            .unwrap_or_default(),
        other => {
            return Err(format!(
                "layout has no usable chain list ({other}); cannot distribute chunks"
            ));
        }
    };
    if indexes.len() != stripe_size {
        return Err(format!(
            "layout maps {stripe_size} stripe slots but its chain list has {} entries",
            indexes.len()
        ));
    }
    indexes
        .into_iter()
        .map(|index| {
            if index == 0 {
                return Err("layout chain list contains a zero chain index".to_string());
            }
            Ok(table.chains[(index - 1) % table.chains.len()])
        })
        .collect()
}

/// Chunks and bytes per layout stripe slot for a whole file.
///
/// The progressive stripe mapping after the first `Q * W` chunks is
/// `slot = (chunk - Q * W) % W`, so only the bounded first stage needs to be
/// iterated (`Q * W`, at most ~65k); the tail is balanced arithmetically.
fn slot_stats(
    decoded: &InodeLayout,
    total_chunks: u64,
    file_length: Option<u64>,
) -> Result<Vec<SlotStats>, String> {
    let width = u64::from(decoded.stripe_size);
    if width == 0 {
        return Err("stripeSize is zero".to_string());
    }
    // Validates the Q/G pair and therefore the mapping itself.
    decoded.chain_slot(0)?;
    let quota = u64::from(decoded.stripe_quota_chunks);
    let growth = u64::from(decoded.stripe_growth_factor);
    let mut stats = vec![SlotStats::default(); width as usize];
    let legacy = quota == 0 || (quota == 255 && growth == 255);
    if legacy {
        let per_slot = total_chunks / width;
        let remainder = total_chunks % width;
        for (slot, stat) in stats.iter_mut().enumerate() {
            let chunks = per_slot + u64::from((slot as u64) < remainder);
            if chunks > 0 {
                *stat = SlotStats {
                    chunks,
                    bytes: 0,
                    first_chunk: Some(slot as u64),
                    last_chunk: Some(slot as u64 + (chunks - 1) * width),
                };
            }
        }
    } else {
        let full = quota * width;
        let stage_chunks = total_chunks.min(full);
        for chunk in 0..stage_chunks {
            let slot = decoded.chain_slot(chunk)?;
            let stat = &mut stats[slot];
            stat.chunks += 1;
            stat.first_chunk = Some(stat.first_chunk.map_or(chunk, |first| first.min(chunk)));
            stat.last_chunk = Some(stat.last_chunk.map_or(chunk, |last| last.max(chunk)));
        }
        let tail = total_chunks - stage_chunks;
        if tail > 0 {
            let per_slot = tail / width;
            let remainder = tail % width;
            for (slot, stat) in stats.iter_mut().enumerate() {
                let chunks = per_slot + u64::from((slot as u64) < remainder);
                if chunks == 0 {
                    continue;
                }
                let first = full + slot as u64;
                let last = first + (chunks - 1) * width;
                stat.chunks += chunks;
                stat.first_chunk = Some(stat.first_chunk.map_or(first, |value| value.min(first)));
                stat.last_chunk = Some(stat.last_chunk.map_or(last, |value| value.max(last)));
            }
        }
    }
    let chunk_size = decoded.chunk_size;
    for stat in &mut stats {
        stat.bytes = stat.chunks * chunk_size;
    }
    if let (Some(length), true) = (file_length, total_chunks > 0) {
        let remainder = length % chunk_size;
        if remainder > 0 {
            let last_chunk = total_chunks - 1;
            let slot = decoded.chain_slot(last_chunk)?;
            stats[slot].bytes = stats[slot].bytes.saturating_sub(chunk_size - remainder);
        }
    }
    Ok(stats)
}

/// Aggregate the per-slot mapping into distinct CR chains.
fn build_cr_chains(
    info: &RoutingInfo,
    decoded: &InodeLayout,
    slot_chains: &[u32],
    stats: &[SlotStats],
) -> Result<Vec<FileChain>, String> {
    let mut order: Vec<u32> = Vec::new();
    let mut chains: std::collections::HashMap<u32, FileChain> = std::collections::HashMap::new();
    for (slot, chain_id) in slot_chains.iter().enumerate() {
        let stat = stats.get(slot).copied().unwrap_or_default();
        let entry = chains.entry(*chain_id).or_insert_with(|| {
            order.push(*chain_id);
            FileChain {
                chain_id: *chain_id,
                chain_version: 0,
                chain_table_id: Some(decoded.table_id),
                chain_table_version: Some(decoded.table_version),
                slots: Vec::new(),
                chunk_count: 0,
                bytes: 0,
                first_chunk: None,
                last_chunk: None,
                targets: Vec::new(),
            }
        });
        entry.slots.push(slot);
        entry.chunk_count += stat.chunks;
        entry.bytes += stat.bytes;
        if let Some(first) = stat.first_chunk {
            entry.first_chunk = Some(entry.first_chunk.map_or(first, |value| value.min(first)));
        }
        if let Some(last) = stat.last_chunk {
            entry.last_chunk = Some(entry.last_chunk.map_or(last, |value| value.max(last)));
        }
    }
    let mut result: Vec<FileChain> = order
        .into_iter()
        .filter_map(|chain_id| chains.remove(&chain_id))
        // Chains mapped by the layout but not yet holding any file chunk are
        // omitted from the distribution; the slot map still shows them.
        .filter(|chain| chain.chunk_count > 0)
        .collect();
    for chain in &mut result {
        let topology = chain_topology(info, chain.chain_id)?;
        chain.chain_version = topology.chain_version;
        // The layout's chain table is authoritative for this file.
        chain.chain_table_id = Some(decoded.table_id);
        chain.chain_table_version = Some(decoded.table_version);
        chain.targets = topology.targets;
    }
    Ok(result)
}

#[derive(Default)]
struct EcNodeDiskAcc {
    hostname: String,
    fragment_chunks: u64,
    ec_chain_ids: BTreeSet<u32>,
    target_ids: BTreeSet<u64>,
    public_states: BTreeSet<String>,
    local_states: BTreeSet<String>,
}

/// Aggregate the file's chunks over the EC (node, disk) targets of their CR
/// group. Uses the cached CR→EC mapping and routing info only; fragment order
/// shuffling does not matter because only the chain *set* per group is counted.
fn compute_ec_placement(
    info: &RoutingInfo,
    decoded: &InodeLayout,
    cr_chains: &[FileChain],
) -> Option<EcPlacementStats> {
    let mapping = info.cr_ec_mappings.values().find(|mapping| {
        mapping.cr_chain_table_id == decoded.table_id
            && mapping.cr_chain_table_version == decoded.table_version
    })?;
    let group_size = mapping
        .encoding_args
        .data_fragments
        .checked_add(mapping.encoding_args.parity_fragments)?;
    if group_size == 0 || mapping.cr_group_size == 0 {
        return None;
    }
    let cr_table = info
        .chain_tables
        .get(&mapping.cr_chain_table_id.to_string())?
        .get(&mapping.cr_chain_table_version.to_string())?;
    let ec_table = info
        .chain_tables
        .get(&mapping.ec_chain_table_id.to_string())?
        .get(&mapping.ec_chain_table_version.to_string())?;
    let cr_index: HashMap<u32, usize> = cr_table
        .chains
        .iter()
        .enumerate()
        .map(|(index, chain)| (*chain, index))
        .collect();

    let mut acc: BTreeMap<(u32, Option<u32>), EcNodeDiskAcc> = BTreeMap::new();
    let mut total_fragment_chunks = 0_u64;
    let mut ec_topologies: HashMap<u32, Vec<TargetPlacement>> = HashMap::new();
    for chain in cr_chains {
        if chain.chunk_count == 0 {
            continue;
        }
        let Some(cr_index) = cr_index.get(&chain.chain_id) else {
            continue;
        };
        let group_index = *cr_index as u64 / u64::from(mapping.cr_group_size);
        let start = match usize::try_from(group_index * u64::from(group_size)) {
            Ok(start) => start,
            Err(_) => continue,
        };
        let end = start.saturating_add(group_size as usize);
        if end > ec_table.chains.len() {
            continue;
        }
        total_fragment_chunks += chain.chunk_count * u64::from(group_size);
        for ec_chain_id in &ec_table.chains[start..end] {
            let targets = match ec_topologies.get(ec_chain_id) {
                Some(targets) => targets,
                None => {
                    let targets = chain_topology(info, *ec_chain_id)
                        .map(|topology| topology.targets)
                        .unwrap_or_default();
                    ec_topologies.insert(*ec_chain_id, targets);
                    ec_topologies.get(ec_chain_id).expect("just inserted")
                }
            };
            for target in targets {
                let entry = acc.entry((target.node_id, target.disk_index)).or_default();
                if entry.hostname.is_empty() {
                    entry.hostname = target.hostname.clone();
                }
                entry.fragment_chunks += chain.chunk_count;
                entry.ec_chain_ids.insert(*ec_chain_id);
                entry.target_ids.insert(target.target_id);
                entry.public_states.insert(target.public_state.to_string());
                entry.local_states.insert(target.local_state.to_string());
            }
        }
    }

    let mut nodes: Vec<EcNodeDiskFrequency> = acc
        .into_iter()
        .map(|((node_id, disk_index), acc)| EcNodeDiskFrequency {
            node_id,
            hostname: acc.hostname,
            disk_index,
            fragment_chunks: acc.fragment_chunks,
            ec_chain_count: acc.ec_chain_ids.len(),
            ec_chain_ids: acc.ec_chain_ids.into_iter().collect(),
            target_ids: acc.target_ids.into_iter().collect(),
            public_states: acc.public_states.into_iter().collect(),
            local_states: acc.local_states.into_iter().collect(),
        })
        .collect();
    // Highest fragment count first, then node/disk for a stable order.
    nodes.sort_by(|a, b| {
        b.fragment_chunks
            .cmp(&a.fragment_chunks)
            .then(a.node_id.cmp(&b.node_id))
            .then(a.disk_index.cmp(&b.disk_index))
    });

    Some(EcPlacementStats {
        cr_chain_table_id: mapping.cr_chain_table_id,
        cr_chain_table_version: mapping.cr_chain_table_version,
        ec_chain_table_id: mapping.ec_chain_table_id,
        ec_chain_table_version: mapping.ec_chain_table_version,
        cr_group_size: mapping.cr_group_size,
        data_fragments: mapping.encoding_args.data_fragments,
        parity_fragments: mapping.encoding_args.parity_fragments,
        total_fragment_chunks,
        nodes,
    })
}

/// Distribute a file's chunks over its CR chains.
///
/// `track` selects the immutable layout used for the mapping (defaults to the
/// file's primary layout version). `offset` is optional: when supplied, the
/// chunk/blob at that offset is resolved for drill-down links.
pub async fn distribute_file(
    http: &reqwest::Client,
    auth_token: &str,
    meta_token: &str,
    info: &RoutingInfo,
    path: &str,
    offset: Option<u64>,
    track: Option<u16>,
) -> Result<FileDistribution, String> {
    let meta_endpoint = meta_serde_endpoint(info)
        .ok_or_else(|| "no meta node with a MetaSerde endpoint in the routing info".to_string())?;
    let stat = stat_path(http, auth_token, meta_token, &meta_endpoint, path).await?;
    let file_type = inode_type_name(&stat);
    if file_type != "File" {
        return Err(format!(
            "'{path}' is a {file_type}, not a regular file; file topology needs a file path"
        ));
    }
    let inode_id = inode_id_from_stat(&stat)
        .ok_or_else(|| format!("meta inode for '{path}' has no readable id"))?;
    let file = file_value(&stat);

    let primary_layout = file.get("layout").filter(|layout| layout.is_object());
    let secondary_layout = file
        .get("secondaryLayout")
        .filter(|layout| layout.is_object());
    let primary_version = primary_layout
        .and_then(|layout| layout.get("version"))
        .and_then(Value::as_u64)
        .unwrap_or(0) as u16;
    let effective_track = track.unwrap_or(primary_version);
    let selected_layout = select_chunk_layout(file, effective_track)?;
    let layouts: Vec<LayoutInfo> = primary_layout
        .into_iter()
        .map(|layout| {
            LayoutInfo::from_value(
                layout,
                true,
                layout.get("version").and_then(Value::as_u64).unwrap_or(0) as u16
                    == effective_track,
            )
        })
        .chain(secondary_layout.into_iter().map(|layout| {
            LayoutInfo::from_value(
                layout,
                false,
                layout.get("version").and_then(Value::as_u64).unwrap_or(0) as u16
                    == effective_track,
            )
        }))
        .collect();

    let layout_chunk_size = selected_layout
        .get("chunkSize")
        .and_then(Value::as_u64)
        .unwrap_or(0);
    if layout_chunk_size == 0 {
        return Err(format!(
            "'{path}': invalid file layout (chunkSize is 0, or the path is not a regular file)"
        ));
    }
    let (decoded, _) = parse_chunk_layout(selected_layout, 0)?;
    let chunk_size = decoded.chunk_size;
    let total_bytes = file.get("length").and_then(Value::as_u64).unwrap_or(0);
    let total_chunks = total_bytes.div_ceil(chunk_size);
    let table = layout_chain_table(info, &decoded)?;
    let slot_chains = layout_slot_chain_ids(info, selected_layout, &decoded)?;
    let stats = slot_stats(&decoded, total_chunks, Some(total_bytes))?;
    let slot_chunk_counts: Vec<u64> = stats.iter().map(|stat| stat.chunks).collect();
    let cr_chains = build_cr_chains(info, &decoded, &slot_chains, &stats)?;
    let ec_placement = compute_ec_placement(info, &decoded, &cr_chains);
    let (chains_kind, chains_base_index, chains_seed) = layout_chain_descriptor(selected_layout);

    let mut notes = Vec::new();
    if total_bytes == 0 {
        notes.push("file is empty: no chunks to distribute".to_string());
    }
    let offset_chunk = match offset {
        None => None,
        Some(offset) => {
            let chunk_index = offset / chunk_size;
            let chunk_index = u32::try_from(chunk_index)
                .map_err(|_| format!("offset {offset} overflows the 32-bit chunk index"))?;
            let slot = decoded.chain_slot(u64::from(chunk_index))?;
            let chain_id = *slot_chains
                .get(slot)
                .ok_or_else(|| format!("stripe slot {slot} is outside the layout's chain list"))?;
            let topology = chain_topology(info, chain_id)?;
            let chunk_id = build_chunk_id_str(inode_id, effective_track, chunk_index);
            Some(OffsetChunk {
                offset,
                offset_in_chunk: offset % chunk_size,
                chunk_index,
                blob_id: chunk_id.clone(),
                chunk_id,
                chain_id,
                chain_version: topology.chain_version,
                chain_table_id: topology.chain_table_id,
                chain_table_version: topology.chain_table_version,
                targets: topology.targets,
            })
        }
    };

    Ok(FileDistribution {
        path: path.to_string(),
        track: effective_track,
        inode: FileMetadata {
            inode_id,
            file_type,
            length_bytes: file.get("length").and_then(Value::as_u64),
            physical_size_bytes: file.get("physicalSize").and_then(Value::as_u64),
            truncate_version: file.get("truncateVer").and_then(Value::as_u64),
            dyn_stripe: file.get("dynStripe").and_then(Value::as_u64).unwrap_or(0) as u32,
            flags: file_flags(file),
            layouts,
        },
        layout: LayoutInfo::from_value(selected_layout, effective_track == primary_version, true),
        chunk_size_bytes: chunk_size,
        total_chunks,
        total_bytes,
        chain_table_id: decoded.table_id,
        chain_table_version: decoded.table_version,
        chain_table_chain_count: table.chains.len(),
        chains_kind,
        chains_base_index,
        chains_seed,
        slot_chains,
        slot_chunk_counts,
        cr_chains,
        ec_placement,
        offset_chunk,
        notes,
    })
}

/// Inspect a blob by id: resolve its CR chain via meta when not supplied.
pub async fn inspect_blob_by_id(
    http: &reqwest::Client,
    auth_token: &str,
    meta_token: &str,
    info: &RoutingInfo,
    blob_id_input: &str,
    chain_id: Option<u32>,
) -> Result<BlobInspection, String> {
    let blob_id =
        blob_id_of(blob_id_input).ok_or_else(|| format!("invalid chunk id '{blob_id_input}'"))?;
    if !is_standard_chunk_id(&blob_id) {
        return Err(format!(
            "'{blob_id_input}' is not a 16-byte file/blob chunk id"
        ));
    }
    let chain_id = match chain_id {
        Some(chain_id) => chain_id,
        None => resolve_blob_chain(http, auth_token, meta_token, info, &blob_id).await?,
    };
    inspect_blob(http, auth_token, info, chain_id, &blob_id).await
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;

    /// Inline MetaChunk payload for a 16 MiB EC blob (8+2 fragments).
    const META_SAMPLE: &str = "JAAAAAECAAAACAICAAAAAQAAANoCAAAFAb16VFwAAAAAAAAAAA==";

    fn sample_bytes() -> Vec<u8> {
        use base64::Engine;
        base64::engine::general_purpose::STANDARD
            .decode(META_SAMPLE)
            .unwrap()
    }

    #[test]
    fn decodes_an_inline_blob_meta() {
        let meta = BlobMeta::decode(&sample_bytes()).unwrap();
        assert_eq!(meta.length, 16 * 1024 * 1024);
        assert_eq!(meta.encoding, 2);
        assert_eq!(meta.encoding_name, "ISA_L_RS_CAUCHY");
        assert_eq!(meta.data_fragments, 8);
        assert_eq!(meta.parity_fragments, 2);
        assert_eq!(meta.ec_table_id, 2);
        assert_eq!(meta.ec_table_version, 1);
        assert_eq!(meta.ec_chain_start, 730);
        assert_eq!(meta.checksum_type, 1);
        assert_eq!(meta.checksum_type_name, "CRC32C");
        assert_eq!(meta.checksum_value, 0x5C54_7ABD);
        assert_eq!(meta.shuffle_seed, 0);
        assert_eq!(meta.total_fragments(), 10);
        assert_eq!(meta.fragment_length(), 2 * 1024 * 1024);
    }

    #[test]
    fn rejects_truncated_and_trailing_blob_meta() {
        let bytes = sample_bytes();
        assert!(BlobMeta::decode(&bytes[..bytes.len() - 1]).is_err());
        let mut longer = bytes.clone();
        longer.push(0);
        assert!(BlobMeta::decode(&longer).is_err());
    }

    #[test]
    fn derives_blob_chunk_family() {
        let data = "00000000-00000000-03E80000-00000000";
        let ids = BlobChunkIds::new(data).unwrap();
        assert_eq!(ids.data, data);
        assert_eq!(ids.meta, "01000000-00000000-03E80000-00000000");
        assert_eq!(ids.gc, "02000000-00000000-03E80000-00000000");
        assert_eq!(ids.ec_fragment, "03000000-00000000-03E80000-00000000");
        // Any family member normalizes back to the data chunk id.
        assert_eq!(blob_id_of(&ids.meta).as_deref(), Some(data));
        assert_eq!(chunk_type_of(&ids.meta), Some(CHUNK_TYPE_META));
        assert!(!is_standard_chunk_id("deadbeef"));
    }

    #[test]
    fn decodes_blob_address() {
        let address = blob_address("00000000-00000000-03E80000-00000000").unwrap();
        assert_eq!(address.inode_id, 1_000);
        assert_eq!(address.track, 0);
        assert_eq!(address.chunk_index, 0);
    }

    fn routing_info(chains: Vec<u32>) -> RoutingInfo {
        let mut info = RoutingInfo::default();
        info.nodes.insert(
            "10".to_string(),
            serde_json::from_value(serde_json::json!({
                "type": "META",
                "app": {
                    "hostname": "meta-10",
                    "serviceGroups": [{"services": ["MetaSerde"], "endpoints": ["rdma://10.0.0.10:8000"]}]
                }
            }))
            .unwrap(),
        );
        info.nodes.insert(
            "20".to_string(),
            serde_json::from_value(serde_json::json!({
                "type": "STORAGE",
                "app": {
                    "hostname": "storage-20",
                    "serviceGroups": [{"services": ["StorageSerde"], "endpoints": ["rdma://10.0.0.20:9000"]}]
                }
            }))
            .unwrap(),
        );
        info.chain_tables.insert(
            "2".to_string(),
            HashMap::from([(
                "1".to_string(),
                serde_json::from_value(serde_json::json!({
                    "chainTableId": 2,
                    "chainTableVersion": 1,
                    "chains": chains,
                    "desc": "ec"
                }))
                .unwrap(),
            )]),
        );
        info
    }

    #[test]
    fn resolves_ec_fragment_chains_in_table_order() {
        let chains: Vec<u32> = (100..120).collect();
        let info = routing_info(chains);
        let meta = BlobMeta::decode(&sample_bytes()).unwrap();
        let fragment_chains = ec_fragment_chain_ids(&info, &meta).unwrap();
        // start=730, table length=20 → indices (730+i) % 20 = 10..20.
        let expected: Vec<u32> = (10..20).map(|i| 100 + i as u32).collect();
        assert_eq!(fragment_chains, expected);
        assert_eq!(fragment_chains.len(), 10);
    }

    #[test]
    fn ec_mapping_and_chain_topology_are_built_from_routing_info() {
        let mut chains: Vec<u32> = (100..120).collect();
        chains.push(10); // chain 10 is the CR chain used by this test
        let mut info = routing_info(chains);
        info.nodes.insert(
            "21".to_string(),
            serde_json::from_value(serde_json::json!({
                "type": "STORAGE",
                "app": {
                    "hostname": "storage-21",
                    "serviceGroups": [{"services": ["StorageSerde"], "endpoints": ["rdma://10.0.0.21:9000"]}]
                }
            }))
            .unwrap(),
        );
        info.targets.insert(
            "1".to_string(),
            serde_json::from_value(serde_json::json!({
                "targetId": 1, "publicState": "SERVING", "localState": "UPTODATE",
                "chainId": 10, "nodeId": 20, "diskIndex": 3, "usedSize": 4096
            }))
            .unwrap(),
        );
        info.targets.insert(
            "2".to_string(),
            serde_json::from_value(serde_json::json!({
                "targetId": 2, "publicState": "SERVING", "localState": "ONLINE",
                "chainId": 10, "nodeId": 21, "diskIndex": 4, "usedSize": 8192
            }))
            .unwrap(),
        );
        info.chains.insert(
            "10".to_string(),
            serde_json::from_value(serde_json::json!({
                "chainId": 10, "chainVersion": 7,
                "targets": [
                    {"targetId": 1, "publicState": "SERVING"},
                    {"targetId": 2, "publicState": "SERVING"}
                ]
            }))
            .unwrap(),
        );
        let topology = chain_topology(&info, 10).unwrap();
        assert_eq!(topology.chain_version, 7);
        assert_eq!(topology.targets.len(), 2);
        assert_eq!(topology.targets[0].role, "HEAD");
        assert_eq!(topology.targets[1].role, "TAIL");
        assert_eq!(topology.targets[0].local_state, "UPTODATE");
        assert_eq!(topology.targets[1].local_state, "ONLINE");
        assert_eq!(topology.targets[0].used_size_bytes, 4096);
        assert_eq!(topology.targets[0].hostname, "storage-20");
        assert_eq!(topology.chain_table_id, Some(2));
    }

    fn legacy_layout(stripe_size: u32) -> InodeLayout {
        InodeLayout {
            table_id: 2,
            table_version: 1,
            chunk_size: 4096,
            stripe_size,
            stripe_quota_chunks: 0,
            stripe_growth_factor: 0,
        }
    }

    #[test]
    fn slot_stats_balance_legacy_layouts_and_partial_last_chunk() {
        let layout = legacy_layout(100);
        let chunk_size = layout.chunk_size;
        let total_chunks = 250_u64;
        let file_length = total_chunks * chunk_size;
        let stats = slot_stats(&layout, total_chunks, Some(file_length)).unwrap();
        assert_eq!(stats.len(), 100);
        assert_eq!(
            stats.iter().map(|stat| stat.chunks).sum::<u64>(),
            total_chunks
        );
        assert_eq!(
            stats.iter().map(|stat| stat.bytes).sum::<u64>(),
            file_length
        );
        assert_eq!(stats[0].chunks, 3);
        assert_eq!(stats[49].chunks, 3);
        assert_eq!(stats[50].chunks, 2);
        assert_eq!(stats[99].chunks, 2);
        assert_eq!(stats[0].first_chunk, Some(0));
        assert_eq!(stats[0].last_chunk, Some(200));
        assert_eq!(stats[99].first_chunk, Some(99));
        assert_eq!(stats[99].last_chunk, Some(199));

        // Last chunk partially filled: only its slot loses the padding bytes.
        let partial = 2 * chunk_size + 1000;
        let stats = slot_stats(&layout, 3, Some(partial)).unwrap();
        assert_eq!(stats.iter().map(|stat| stat.bytes).sum::<u64>(), partial);
        assert_eq!(stats[2].bytes, 1000);
    }

    #[test]
    fn slot_stats_match_the_chain_slot_mapping_for_progressive_layouts() {
        let layout = InodeLayout {
            stripe_quota_chunks: 8,
            stripe_growth_factor: 4,
            ..legacy_layout(100)
        };
        let chunk_size = layout.chunk_size;
        for total_chunks in [0_u64, 1, 7, 100, 799, 800, 801, 2500] {
            let stats = slot_stats(&layout, total_chunks, Some(total_chunks * chunk_size)).unwrap();
            let mut expected = vec![0_u64; 100];
            for chunk in 0..total_chunks {
                expected[layout.chain_slot(chunk).unwrap()] += 1;
            }
            let actual: Vec<u64> = stats.iter().map(|stat| stat.chunks).collect();
            assert_eq!(actual, expected, "total_chunks={total_chunks}");
            assert_eq!(
                stats.iter().map(|stat| stat.bytes).sum::<u64>(),
                total_chunks * chunk_size
            );
        }
    }

    #[test]
    fn layout_slot_chain_ids_decode_chain_lists() {
        let info = routing_info((100..120).collect());
        let layout = serde_json::json!({
            "tableId": 2,
            "tableVersion": 1,
            "chunkSize": 4096,
            "stripeSize": 3,
            "stripeQuotaChunks": 0,
            "stripeGrowthFactor": 0,
            "chains": {"type": "ChainList", "value": {"chainIndexes": [3, 1, 2]}},
        });
        let decoded: InodeLayout = serde_json::from_value(layout.clone()).unwrap();
        let ids = layout_slot_chain_ids(&info, &layout, &decoded).unwrap();
        // 1-based chain indexes into table chains [100, 101, 102].
        assert_eq!(ids, vec![102, 100, 101]);

        let (kind, base, seed) = layout_chain_descriptor(&layout);
        assert_eq!(kind, "ChainList");
        assert_eq!((base, seed), (None, None));
    }

    #[test]
    fn layout_slot_chain_ids_decode_chain_ranges() {
        let info = routing_info((100..120).collect());
        let layout = serde_json::json!({
            "tableId": 2,
            "tableVersion": 1,
            "chunkSize": 4096,
            "stripeSize": 4,
            "stripeQuotaChunks": 0,
            "stripeGrowthFactor": 0,
            "chains": {"type": "ChainRange", "value": {"baseIndex": 1, "seed": 0}},
        });
        let decoded: InodeLayout = serde_json::from_value(layout.clone()).unwrap();
        let ids = layout_slot_chain_ids(&info, &layout, &decoded).unwrap();
        // ChainRange expands (and shuffles, even with seed 0) into 1-based
        // chain indexes; table chains are 100..120.
        let expected: Vec<u32> = hf3fs_client::expand_chain_range(1, 4, 0)
            .into_iter()
            .map(|index| 100 + (index - 1) as u32)
            .collect();
        assert_eq!(ids, expected);
    }

    #[test]
    fn build_cr_chains_merges_slots_and_filters_empty_chains() {
        let mut info = routing_info((100..120).collect());
        // chain 100: two targets; chain 101: one target.
        for (chain_id, target_ids) in [(100_u32, vec![1_u64, 2_u64]), (101, vec![3])] {
            let targets: Vec<serde_json::Value> = target_ids
                .iter()
                .map(|target_id| {
                    serde_json::json!({"targetId": target_id, "publicState": "SERVING"})
                })
                .collect();
            info.chains.insert(
                chain_id.to_string(),
                serde_json::from_value(serde_json::json!({
                    "chainId": chain_id, "chainVersion": 7, "targets": targets
                }))
                .unwrap(),
            );
        }
        // All targets live on node 20 (present in the routing info fixture).
        for (target_id, disk_index) in [(1_u64, 0_u32), (2, 1), (3, 2)] {
            info.targets.insert(
                target_id.to_string(),
                serde_json::from_value(serde_json::json!({
                    "targetId": target_id, "publicState": "SERVING", "localState": "UPTODATE",
                    "chainId": 100, "nodeId": 20, "diskIndex": disk_index, "usedSize": 1
                }))
                .unwrap(),
            );
        }

        // Slots 0/1 map to chain 100; slot 2 maps to chain 101; slot 3 is empty.
        let layout = serde_json::json!({
            "tableId": 2, "tableVersion": 1, "chunkSize": 4096, "stripeSize": 4,
            "stripeQuotaChunks": 0, "stripeGrowthFactor": 0,
            "chains": {"type": "ChainList", "value": {"chainIndexes": [1, 1, 2, 3]}}
        });
        let decoded: InodeLayout = serde_json::from_value(layout.clone()).unwrap();
        let slot_chains = layout_slot_chain_ids(&info, &layout, &decoded).unwrap();
        // 1-based chain indexes into the fixture's chain table (100..120).
        assert_eq!(slot_chains, vec![100, 100, 101, 102]);
        let stats = vec![
            SlotStats {
                chunks: 2,
                bytes: 8192,
                first_chunk: Some(0),
                last_chunk: Some(1),
            },
            SlotStats {
                chunks: 1,
                bytes: 4096,
                first_chunk: Some(2),
                last_chunk: Some(2),
            },
            SlotStats {
                chunks: 1,
                bytes: 4096,
                first_chunk: Some(3),
                last_chunk: Some(3),
            },
            SlotStats::default(),
        ];
        let chains = build_cr_chains(&info, &decoded, &slot_chains, &stats).unwrap();
        // Empty slots/chains are filtered; chain 100 receives both slots.
        assert_eq!(chains.len(), 2);
        assert_eq!(chains[0].chain_id, 100);
        assert_eq!(chains[0].slots, vec![0, 1]);
        assert_eq!(chains[0].chunk_count, 3);
        assert_eq!(chains[0].bytes, 12288);
        assert_eq!(chains[0].first_chunk, Some(0));
        assert_eq!(chains[0].last_chunk, Some(2));
        assert_eq!(chains[0].targets.len(), 2);
        assert_eq!(chains[1].chain_id, 101);
        assert_eq!(chains[1].slots, vec![2]);
        assert_eq!(chains[1].targets.len(), 1);
    }

    fn ec_routing_info() -> RoutingInfo {
        let mut info = routing_info((100..120).collect());
        info.nodes.insert(
            "21".to_string(),
            serde_json::from_value(serde_json::json!({
                "type": "STORAGE",
                "app": {
                    "hostname": "storage-21",
                    "serviceGroups": [{"services": ["StorageSerde"], "endpoints": ["rdma://10.0.0.21:9000"]}]
                }
            }))
            .unwrap(),
        );
        // CR table 1@1 with 6 chains; EC table 2@1 with 10 chains.
        info.chain_tables.insert(
            "1".to_string(),
            HashMap::from([(
                "1".to_string(),
                serde_json::from_value(serde_json::json!({
                    "chainTableId": 1, "chainTableVersion": 1,
                    "chains": (100..106).collect::<Vec<u32>>(), "desc": "cr"
                }))
                .unwrap(),
            )]),
        );
        info.chain_tables
            .get_mut("2")
            .unwrap()
            .get_mut("1")
            .unwrap()
            .chains = (500..510).collect();
        for index in 0..10_u32 {
            let chain_id = 500 + index;
            let (node_id, disk_index) = if index < 2 { (20, 0) } else { (21, 1) };
            info.chains.insert(
                chain_id.to_string(),
                serde_json::from_value(serde_json::json!({
                    "chainId": chain_id, "chainVersion": 9,
                    "targets": [{"targetId": u64::from(chain_id) * 10, "publicState": "SERVING"}]
                }))
                .unwrap(),
            );
            info.targets.insert(
                (u64::from(chain_id) * 10).to_string(),
                serde_json::from_value(serde_json::json!({
                    "targetId": u64::from(chain_id) * 10,
                    "publicState": "SERVING", "localState": "UPTODATE",
                    "chainId": chain_id, "nodeId": node_id, "diskIndex": disk_index, "usedSize": 0
                }))
                .unwrap(),
            );
        }
        info.cr_ec_mappings.insert(
            "1".to_string(),
            serde_json::from_value(serde_json::json!({
                "crEcMappingId": 1,
                "crChainTableId": 1, "crChainTableVersion": 1,
                "ecChainTableId": 2, "ecChainTableVersion": 1,
                "crGroupSize": 6,
                "encodingArgs": {
                    "encodingType": "ISA_L_RS_CAUCHY",
                    "dataFragments": 8, "parityFragments": 2, "wordSize": 8
                }
            }))
            .unwrap(),
        );
        info
    }

    fn file_chain(chain_id: u32, chunk_count: u64) -> FileChain {
        FileChain {
            chain_id,
            chain_version: 0,
            chain_table_id: Some(1),
            chain_table_version: Some(1),
            slots: Vec::new(),
            chunk_count,
            bytes: chunk_count * 4096,
            first_chunk: None,
            last_chunk: None,
            targets: Vec::new(),
        }
    }

    #[test]
    fn ec_placement_counts_fragment_chunks_per_node_disk() {
        let info = ec_routing_info();
        let decoded = InodeLayout {
            table_id: 1,
            table_version: 1,
            chunk_size: 4096,
            stripe_size: 6,
            ..Default::default()
        };
        let cr_chains = vec![file_chain(100, 2), file_chain(101, 1)];
        let stats = compute_ec_placement(&info, &decoded, &cr_chains).unwrap();
        assert_eq!(stats.data_fragments, 8);
        assert_eq!(stats.parity_fragments, 2);
        assert_eq!(stats.cr_group_size, 6);
        // 3 file chunks × (8 + 2) fragments.
        assert_eq!(stats.total_fragment_chunks, 30);
        assert_eq!(stats.nodes.len(), 2);
        // Sorted by fragment count, highest first.
        assert_eq!(stats.nodes[0].node_id, 21);
        assert_eq!(stats.nodes[0].disk_index, Some(1));
        assert_eq!(stats.nodes[0].fragment_chunks, 24);
        assert_eq!(stats.nodes[0].ec_chain_count, 8);
        assert_eq!(
            stats.nodes[0].ec_chain_ids,
            (502..510).collect::<Vec<u32>>()
        );
        assert_eq!(stats.nodes[1].node_id, 20);
        assert_eq!(stats.nodes[1].disk_index, Some(0));
        assert_eq!(stats.nodes[1].fragment_chunks, 6);
        assert_eq!(stats.nodes[1].ec_chain_count, 2);
        assert_eq!(stats.nodes[1].ec_chain_ids, vec![500, 501]);

        // No mapping for the layout's table → no EC statistics.
        assert!(compute_ec_placement(&info, &InodeLayout::default(), &cr_chains).is_none());
    }

    #[test]
    fn rewrite_mount_path_accepts_meta_and_full_mount_paths() {
        fn cluster(name: &str) -> ClusterInfo {
            ClusterInfo {
                name: name.to_string(),
                endpoints: Vec::new(),
                auth_token: String::new(),
                secondary_auth_token: String::new(),
                meta_token: String::new(),
                filter_nodes: Default::default(),
                is_test: false,
                chain_filter_prefix: String::new(),
                target_filter_prefix: String::new(),
            }
        }
        let clusters = vec![
            cluster("example_test_cluster"),
            cluster("example"),
            cluster("other_data_cluster"),
        ];
        for (input, expected) in [
            ("/namespace/private/file.bin", "/namespace/private/file.bin"),
            (
                "/example/test-cluster/namespace/private/file.bin",
                "/namespace/private/file.bin",
            ),
            (
                "/mnt-example/test-cluster/namespace/private/file.bin",
                "/namespace/private/file.bin",
            ),
            (
                "/example/test-cluster/3fs-virt/namespace/private/file.bin",
                "/namespace/private/file.bin",
            ),
            (
                "/example/test-cluster/3fs-virt/iovs/file.bin",
                "/iovs/file.bin",
            ),
            (
                "/other/data-cluster/namespace/shared/file.bin",
                "/namespace/shared/file.bin",
            ),
            ("/example/test-cluster/3fs-virt", "/"),
            ("/example/test-cluster/3fs-virt/", "/"),
            ("/example/test-cluster", "/"),
            ("/example", "/example"),
            ("/example-only", "/example-only"),
        ] {
            assert_eq!(
                rewrite_mount_path(input, &clusters),
                expected,
                "input={input}"
            );
        }
    }
}
