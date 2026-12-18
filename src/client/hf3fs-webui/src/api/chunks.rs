//! Chunks API: resolve a file path + offset to a chunk id, and query a chunk's
//! chain/replicas. These endpoints issue live meta/storage RPCs.
//!
//! Both handlers mirror the HTML pages (`handlers::handle_chunks` /
//! `handlers::handle_chunk_check`):
//!
//! * `GET /api/v1/clusters/{cluster}/chunks/resolve?path=&offset=&track=`
//!   (`resolve`) — a live meta `MetaSerde/stat` looks the path up; the chunk id
//!   is derived from the inode id, the layout's `version` (the chunk "track")
//!   and `offset / layout.chunkSize`. Cheap: exactly one meta RPC.
//! * `GET /api/v1/clusters/{cluster}/chunks/{chunk_id}?chain_id=&track=&include_check=`
//!   (`query`) — an optional inode `MetaSerde/batchStat` (best effort: fills
//!   `inode`/`layout` and, when `chain_id` is absent, auto-resolves the chain
//!   from the inode layout exactly like the page), then one concurrent
//!   `StorageSerde/queryChunk` per chain replica. `include_check=true` adds one
//!   `StorageSerde/batchRead` checksum verification per replica
//!   (`FORCE_VERIFY_CHECKSUM|BYPASS_RDMAXMIT`, same as the page's Check button).
//!
//! Concurrency: the routing-info cache read lock is held only for a
//! synchronous snapshot (a `RoutingInfo` clone plus the `meta` object); every
//! meta/storage RPC runs after it has been dropped. Replica RPCs are fanned out
//! with `futures::future::join_all`, and per-replica failures stay per replica
//! (`replicas[].error`) — they never turn into a 5xx for the whole request.
//!
//! Error mapping: invalid input (chunk id, chain_id, track, offset, path,
//! unusable file layout) ⇒ `400`; unknown cluster ⇒ `404`; a full mount path
//! that belongs to another configured cluster ⇒ `307` to that cluster's
//! endpoint; routing
//! info never fetched ⇒ `503`; unknown chain id ⇒ `404`; meta `stat` RPC
//! failure ⇒ `502`.
//! Chain auto-resolution failures are *not* HTTP errors: they are reported as
//! `chunk.chain_resolution_error` with `chunk.chain_id: null` and no replicas,
//! mirroring the HTML result page.
//!
//! Secrets: the storage/meta endpoints and the cluster auth tokens are never
//! emitted. The raw `queryChunk` `target` object is included verbatim; it is
//! chunk/target metadata only (the chunk-check RPC is executed server-side, so
//! no token has to leave the process).

use std::collections::HashMap;
use std::sync::Arc;
use std::time::Duration;

use axum::extract::{Path, Query, State};
use hf3fs_client::{
    BatchStatRsp, ClientError, InodeLayout, NodeInfo, NodeType, QueryChunkRsp, RoutingInfo,
};
use serde::Serialize;
use serde_json::Value;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::handlers::{parse_chunk_layout, select_chunk_layout};
use crate::state::{normalize_endpoint_pub, ClusterInfo};
use crate::views::chunks::{build_chunk_id_str, parse_chunk_id, parse_size};

use super::schemas::{ErrorBody, Meta};
use super::{
    json_ok, load_cluster, query_bool, query_text, query_u32, routing_info as routing_info_of,
    ApiError, ApiResult,
};

/// Auto-resolution is impossible for the variable-length chunk ids (e.g.
/// KvCache keys): they carry no inode id / chunk number.
const VARIABLE_LENGTH_CHUNK_ID_ERROR: &str =
    "Cannot auto-resolve chain ID for variable-length chunk IDs; please specify a chain ID";
/// The routing snapshot has no meta node with a `MetaSerde` endpoint, so the
/// inode lookup that drives chain resolution cannot be made.
const NO_META_NODE_ERROR: &str = "No meta node found in routing info";

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/chunks/resolve` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkResolveResponse {
    pub meta: Meta,
    pub input: ChunkResolveInput,
    /// Inode the path resolved to.
    pub inode: ResolvedInode,
    /// Layout used for the chunk-id computation.
    pub layout: ChunkLayout,
    /// Canonical dash-separated hex chunk id.
    pub chunk_id: String,
    /// Always `false`: the meta lookup is never cached.
    pub cached: bool,
}

/// Echo of the chunk-resolve query parameters.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkResolveInput {
    /// File path as supplied by the caller.
    pub path: String,
    /// Byte offset used for the chunk-index computation.
    pub offset: u64,
}

/// Inode of a resolved path.
#[derive(Debug, Serialize, ToSchema)]
pub struct ResolvedInode {
    /// `InodeId` formatted as `0x` plus 16 hex digits.
    pub id: String,
    /// File length in bytes; `null` when the inode has no readable length.
    pub length_bytes: Option<u64>,
}

/// Immutable chunk layout of a file (a.k.a. its chunk table mapping).
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkLayout {
    /// Chain table id.
    pub table_id: u64,
    /// Chain table version.
    pub table_version: u64,
    /// `chunkSize` in bytes.
    pub chunk_size_bytes: u64,
    /// Number of chains a stripe is spread over.
    pub stripe_size: u64,
    /// Initial chunks per chain (layout `Q`).
    pub stripe_quota_chunks: u64,
    /// Cumulative width multiplier (layout `G`).
    pub stripe_growth_factor: u64,
    /// Layout version, i.e. the chunk track.
    pub version: u64,
}

/// `GET /api/v1/clusters/{cluster}/chunks/{chunk_id}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkQueryResponse {
    pub meta: Meta,
    pub input: ChunkQueryInput,
    pub chunk: ChunkInfo,
    /// One entry per chain target resolvable in routing info, in chain-target order.
    pub replicas: Vec<ChunkReplica>,
}

/// Echo of the chunk-query path/query parameters.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkQueryInput {
    /// Raw chunk id path parameter.
    pub chunk_id: String,
    /// Explicit `chain_id` query parameter, if any.
    pub chain_id_input: Option<u32>,
    /// Effective track: explicit `track`, else the chunk id's track, else 0.
    pub track: u16,
}

/// The queried chunk and its chain resolution.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkInfo {
    /// Canonical uppercase dash-separated chunk id used for the storage RPCs.
    pub chunk_id: String,
    /// Same value as `chunk_id` (kept for compatibility).
    pub canonical_chunk_id: String,
    /// Inode id embedded in a 16-byte chunk id; `null` for variable-length ids.
    pub inode_id: Option<u64>,
    /// Track embedded in a 16-byte chunk id.
    pub track: Option<u16>,
    /// Chunk number embedded in a 16-byte chunk id.
    pub chunk_number: Option<u32>,
    /// Chain id (explicit, or auto-resolved from the inode layout).
    pub chain_id: Option<u32>,
    /// Why chain auto-resolution failed; `null` on success or when `chain_id` was supplied.
    pub chain_resolution_error: Option<String>,
    /// Inode shown for the chunk (only for plausible embedded inode ids).
    pub inode: Option<ChunkInode>,
    /// Immutable layout selected by the effective track; `null` when undecodable.
    pub layout: Option<ChunkLayout>,
    /// Chains of the resolved chain table, in table order (empty without auto-resolution).
    pub chain_table_chains: Vec<u32>,
}

/// Inode shown for a chunk query.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkInode {
    /// `InodeId` formatted as `0x` plus 16 hex digits; `null` when unreadable.
    pub id: Option<String>,
    /// File length in bytes.
    pub length_bytes: Option<u64>,
}

/// One chain target of the queried chunk with the result of its live `queryChunk`.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChunkReplica {
    pub target_id: u64,
    pub node_id: u32,
    pub hostname: String,
    pub disk_index: Option<u32>,
    /// `HEAD`, `MIDDLE`, `TAIL` or `HEAD+TAIL` (single-target chain).
    #[schema(value_type = String)]
    pub role: &'static str,
    /// Target public-state wire string.
    #[schema(value_type = String)]
    pub public_state: &'static str,
    /// Target local-state wire string.
    #[schema(value_type = String)]
    pub local_state: &'static str,
    /// Raw storage `queryChunk` target object; `null` when the RPC failed.
    #[schema(value_type = Object)]
    pub target: Value,
    /// Raw storage `queryChunk` `Result<ChunkMetadata>` object; `null` when the RPC failed.
    #[schema(value_type = Object)]
    pub meta: Value,
    /// Per-replica RPC failure; `null` when the RPC succeeded.
    pub error: Option<String>,
    /// Cheap check data available without an extra RPC; `null` on RPC failure.
    pub check: Option<ReplicaCheck>,
    /// Checksum verification result; only set with `include_check=true`.
    pub check_result: Option<CheckResult>,
}

/// Cheap per-replica check data (no extra RPC).
#[derive(Debug, Serialize, ToSchema)]
pub struct ReplicaCheck {
    /// Mirrors the page's Check-button condition: the chunk has a positive size.
    pub available: bool,
    /// `vChainId.chainVer` of the replica's target object.
    pub chain_version: u32,
    /// Chunk size in bytes from the `queryChunk` metadata.
    pub length_bytes: u64,
}

/// Result of one `StorageSerde/batchRead` checksum verification.
#[derive(Debug, Serialize, ToSchema)]
#[serde(untagged)]
pub enum CheckResult {
    Ok(CheckResultOk),
    Failed(CheckResultFailed),
}

/// Successful checksum verification.
#[derive(Debug, Serialize, ToSchema)]
pub struct CheckResultOk {
    /// Always `true`.
    pub ok: bool,
    /// Read length in bytes.
    pub length: u32,
    /// Checksum type wire string (e.g. `CRC32C`).
    pub checksum_type: String,
    /// `0x` plus 8 uppercase hex digits: the bitwise NOT of the raw checksum value.
    pub checksum_value: String,
}

/// Failed checksum verification.
#[derive(Debug, Serialize, ToSchema)]
pub struct CheckResultFailed {
    /// Always `false`.
    pub ok: bool,
    /// Storage RPC error.
    pub error: String,
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/chunks/resolve` — path + offset → chunk id.
///
/// Query: `path` (required), `offset` (default 0; a bare byte count or a
/// `K|KiB|M|MiB|G|GiB|T|TiB` size suffix is accepted), `track` (optional; the
/// layout version to resolve against).
///
/// The page resolves with the file's **primary** layout (`stat.type.value.layout`)
/// and uses that layout's `version` as the chunk track. `track` defaults to that
/// primary layout's version (not to 0, so migrated files keep resolving the way
/// the page does); when `track` is supplied the immutable layout with that
/// version is selected instead (`layout`/`secondaryLayout`). Full mount paths
/// (`/<deployment>/<cluster-dir>[/3fs-virt]/...`) are rewritten to their meta
/// path (`/example/test-cluster/user/f` → `/user/f`,
/// `/example/test-cluster/3fs-virt/user/f` → `/user/f`), exactly like the page.
/// A full mount path whose cluster is not `{cluster}` redirects (`307`) to the
/// same endpoint on the cluster named by the path. A path that does not name a
/// configured cluster is treated as a meta path.
///
/// Response:
/// `{meta, input:{path,offset}, inode:{id,length_bytes}|null,
///   layout:{table_id,table_version,chunk_size_bytes,stripe_size,stripe_quota_chunks,
///   stripe_growth_factor,version}|null, chunk_id, cached:false}`.
///
/// Offsets are not bounds-checked against the file length (the page does not
/// either); `offset / chunkSize` is cast to `u32` (wrapping on overflow), also
/// matching the page.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chunks/resolve",
    tag = "Chunks",
    summary = "Resolve a file path and offset to a chunk id",
    description = "Derives a chunk id from a file path and a byte offset using exactly one live meta `MetaSerde/stat` RPC; the lookup is never cached (`cached` is always false). The chunk id encodes the inode id, the chunk track (layout version) and `offset / layout.chunkSize`. `track` defaults to the file's primary layout version; when supplied, the immutable layout with that version (`layout`/`secondaryLayout` of the inode) is used instead. Paths may be a meta path or a full mount path: a leading `/<deployment>/<cluster-dir>` prefix (plus a `3fs-virt` virtual-root component) is stripped before the meta lookup (`/example/test-cluster/user/f` and `/example/test-cluster/3fs-virt/user/f` both become `/user/f`), exactly like the HTML page. A full mount path that names another configured cluster answers `307 Temporary Redirect` to that cluster's `chunks/resolve` (query preserved). Offsets are not bounds-checked against the file length.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("path" = String, Query, description = "File path: a meta path or a full mount path (`/<deployment>/<cluster-dir>[/3fs-virt]/...`). The mount prefix is stripped; a path naming another configured cluster redirects to that cluster."),
        ("offset" = Option<String>, Query, description = "Byte offset into the file (default 0). Accepts a bare byte count or a `K|KiB|M|MiB|G|GiB|T|TiB` suffix."),
        ("track" = Option<u16>, Query, description = "Chunk track (layout version) to resolve against; defaults to the file's primary layout version."),
    ),
    responses(
        (status = 200, description = "Resolved chunk id, inode and layout.", body = ChunkResolveResponse),
        (status = 400, description = "Missing/invalid path, offset or track, or an unusable file layout.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 307, description = "The path belongs to another configured cluster; the Location header points at the same query on that cluster.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 502, description = "The meta stat RPC failed for this path.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet or contains no meta node.", body = ErrorBody),
    )
)]
pub async fn resolve(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let ChunkCluster {
        cluster,
        meta,
        routing,
    } = chunk_cluster(&state, &cluster_name).await?;

    let path = query_text(&query, "path")
        .ok_or_else(|| ApiError::bad_request("missing required query parameter 'path'"))?
        .to_string();
    let offset = match query.get("offset") {
        Some(raw) if !raw.trim().is_empty() => parse_size(raw)
            .map_err(|e| ApiError::bad_request(format!("invalid offset '{raw}': {e}")))?,
        _ => 0,
    };
    let track = query_u16(&query, "track")?;

    if let Some(response) =
        super::path_cluster_redirect(&state, &cluster_name, &path, "chunks/resolve", &query).await?
    {
        return Ok(response);
    }

    let info = routing?;
    let meta_endpoint = meta_serde_endpoint(&info).ok_or_else(|| {
        ApiError::unavailable(format!("{NO_META_NODE_ERROR}: cannot resolve a file path"))
    })?;
    let (auth_token, meta_token) = auth_tokens(&cluster);
    let client = hf3fs_client::NodeClient::with_shared_http(state.app.http.clone(), meta_endpoint)
        .with_auth(auth_token);
    let clusters = state.app.list_clusters().await;
    let stat_path = crate::topology::rewrite_mount_path(&path, &clusters);
    let rsp = client
        .stat_by_path(&stat_path, &meta_token)
        .await
        .map_err(|e| ApiError::bad_gateway(format!("meta stat for '{path}' failed: {e}")))?;

    let stat = rsp
        .get("stat")
        .ok_or_else(|| ApiError::bad_gateway("meta stat response contains no inode"))?;
    let inode_id = inode_id(stat)
        .ok_or_else(|| ApiError::bad_gateway("meta stat response inode has no readable id"))?;
    let file = file_value(stat);
    let layout = match track {
        Some(track) => select_chunk_layout(file, track).map_err(|e| {
            ApiError::bad_request(format!("cannot resolve '{path}' for track {track}: {e}"))
        })?,
        None => file.get("layout").filter(|layout| layout.is_object()).ok_or_else(|| {
            ApiError::bad_request(format!(
                "cannot resolve file '{path}': invalid layout (chunkSize may be 0 or the path is not a regular file)"
            ))
        })?,
    };
    let chunk_size = num(layout, "chunkSize");
    if chunk_size == 0 {
        return Err(ApiError::bad_request(format!(
            "cannot resolve file '{path}': invalid layout (chunkSize may be 0 or the path is not a regular file)"
        )));
    }
    let version = num(layout, "version");
    let chunk_id = build_chunk_id_str(inode_id, version as u16, chunk_index(offset, chunk_size));

    Ok(json_ok(ChunkResolveResponse {
        meta,
        input: ChunkResolveInput { path, offset },
        inode: ResolvedInode {
            id: format!("0x{inode_id:016x}"),
            length_bytes: inode_length(file),
        },
        layout: layout_from_raw(layout),
        chunk_id,
        cached: false,
    }))
}

/// `GET /api/v1/clusters/{cluster}/chunks/{chunk_id}` — chain + replica lookup
/// for one chunk id.
///
/// Query: `chain_id` (optional; auto-resolved through the inode's layout when
/// absent, exactly like the page), `track` (optional; overrides the chunk id's
/// embedded track when selecting the immutable layout), `include_check`
/// (default `false`; `true` runs the per-replica `batchRead` checksum check).
///
/// `chunk.chunk_id`/`chunk.canonical_chunk_id` are both the canonical uppercase
/// dash-separated id used for the storage RPCs (the raw path parameter is
/// echoed in `input.chunk_id`). `chunk.track`/`chunk.chunk_number`/`chunk.inode_id`
/// are only present for 16-byte chunk ids. `chunk.layout` is the immutable
/// layout selected by the effective track (the layout used for chain
/// resolution), not the file's primary layout. `chain_table_chains` lists the
/// resolved chain table's chains, in table order; it is empty when `chain_id`
/// was supplied explicitly (no chain resolution was needed).
///
/// Replicas are in chain-target order (the page's contract); targets whose node/
/// endpoint/target entry is missing from the routing snapshot are skipped like
/// the page does, so a filtered chain can return fewer replicas than it has
/// targets. `role` is `HEAD`, `MIDDLE`, `TAIL` or `HEAD+TAIL` for a
/// single-target chain.
///
/// `check` (cheap, no RPC) is present when the replica's `queryChunk` succeeded:
/// `{available, chain_version, length_bytes}` where `available` mirrors the page's
/// Check-button condition (a positive chunk size; the endpoint always exists for
/// a retained replica) and `chain_version` comes from the target's
/// `vChainId.chainVer`. `check_result` is only filled with `include_check=true`
/// and has the page's `/api/chunk-check` shape:
/// `{ok:true,length,checksum_type,checksum_value}` or `{ok:false,error}`.
/// `checksum_value` is the page's bitwise-NOT convention (`0x{!value:08X}`).
///
/// 404 when the (input or resolved) chain id is not in the routing snapshot;
/// an unresolvable chain (auto-resolution failure) is a 200 with
/// `chunk.chain_resolution_error` and zero replicas.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chunks/{chunk_id}",
    tag = "Chunks",
    summary = "Query one chunk's chain and replicas",
    description = "Performs live RPCs: optionally one best-effort meta `MetaSerde/batchStat` (fills `inode`/`layout` and, when `chain_id` is absent, auto-resolves the chain from the inode layout exactly like the HTML page), then one concurrent `StorageSerde/queryChunk` per chain target that is fully resolvable in routing info. With `include_check=true` one `StorageSerde/batchRead` checksum verification is added per replica (same as the page's Check button); `check_result.checksum_value` uses the page's bitwise-NOT convention (`0x` plus `!value` as 8 uppercase hex digits). Per-replica RPC failures are reported in `replicas[].error` and never turn the whole request into a 5xx. Replicas are in chain-target order, and targets missing from the routing snapshot are skipped. When the chain cannot be auto-resolved the response is still a 200 with `chunk.chain_resolution_error` and zero replicas; an unknown explicit or resolved chain id is a 404.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chunk_id" = String, Path, description = "Chunk id in dash-separated hex form, e.g. `00000000-00000000-03E80000-00000000`; shorter variable-length ids are accepted."),
        ("chain_id" = Option<u32>, Query, description = "Explicit chain id; when omitted the chain is auto-resolved through the inode layout."),
        ("track" = Option<u16>, Query, description = "Chunk track (layout version) overriding the track embedded in the chunk id."),
        ("include_check" = Option<bool>, Query, description = "`true` runs one checksum verification (`batchRead`) per replica (default false)."),
    ),
    responses(
        (status = 200, description = "Chunk, chain and per-replica results.", body = ChunkQueryResponse),
        (status = 400, description = "Invalid chunk id, chain_id or track.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or chain id.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn query(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, chunk_id_input)): Path<(String, String)>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let ChunkCluster {
        cluster,
        meta,
        routing,
    } = chunk_cluster(&state, &cluster_name).await?;
    let info = routing?;

    let parsed = parse_chunk_id(&chunk_id_input).ok_or_else(|| {
        ApiError::bad_request(format!(
            "invalid chunk id '{chunk_id_input}': expected dash-separated hex, e.g. 00000000-00000000-03E80000-00000000"
        ))
    })?;
    let chain_id_input = query_u32(&query, "chain_id")?;
    let track_input = query_u16(&query, "track")?;
    let include_check = query_bool(&query, "include_check").unwrap_or(false);
    // The track selects the immutable layout; it defaults to the track embedded
    // in the chunk id and only falls back to 0 for variable-length chunk ids.
    let track = track_input.or(parsed.track).unwrap_or(0);

    let (auth_token, meta_token) = auth_tokens(&cluster);
    let shared_http = state.app.http.clone();
    let meta_endpoint = meta_serde_endpoint(&info);
    let chunk_num = parsed.chunk_num;
    let inode_id_input = parsed.inode_id;

    // One batchStat feeds both the display inode and chain auto-resolution.
    let need_chain_resolution =
        chain_id_input.is_none() && inode_id_input.is_some() && chunk_num.is_some();
    let plausible_inode_id = inode_id_input.filter(|id| *id != 0 && *id != u64::MAX);
    let inode_fetch: Option<Result<BatchStatRsp, ClientError>> =
        match (meta_endpoint.as_deref(), inode_id_input) {
            (Some(endpoint), Some(inode_id))
                if need_chain_resolution || plausible_inode_id.is_some() =>
            {
                let client = hf3fs_client::NodeClient::with_shared_http(
                    shared_http.clone(),
                    endpoint.to_string(),
                )
                .with_auth(auth_token.clone());
                Some(client.batch_stat(vec![inode_id], &meta_token).await)
            }
            _ => None,
        };
    let fetched_inode: Option<Value> = inode_fetch
        .as_ref()
        .and_then(|rsp| rsp.as_ref().ok())
        .and_then(|rsp| rsp.inodes.first().cloned().flatten());
    // The page only shows inode/layout rows for plausible inode ids.
    let display_inode: Option<&Value> = if plausible_inode_id.is_some() {
        fetched_inode.as_ref()
    } else {
        None
    };

    // Decode the immutable layout selected by the track; used both to resolve
    // the chain and to describe it in the response.
    let layout_attempt: Option<Result<(&Value, InodeLayout, usize), String>> =
        match (fetched_inode.as_ref(), chunk_num) {
            (Some(inode), Some(chunk_num)) => {
                Some(decode_layout(file_value(inode), track, chunk_num))
            }
            _ => None,
        };

    let mut resolved_chain: Option<u32> = None;
    let mut chain_table_chains: Vec<u32> = Vec::new();
    let mut chain_resolution_error: Option<String> = None;
    if chain_id_input.is_none() {
        if inode_id_input.is_none() || chunk_num.is_none() {
            chain_resolution_error = Some(VARIABLE_LENGTH_CHUNK_ID_ERROR.to_string());
        } else if meta_endpoint.is_none() {
            chain_resolution_error = Some(NO_META_NODE_ERROR.to_string());
        } else {
            match inode_fetch.as_ref() {
                Some(Err(e)) => {
                    chain_resolution_error = Some(format!("Meta batchStat failed: {e}"))
                }
                Some(Ok(_)) => match layout_attempt.as_ref() {
                    Some(Ok((layout, decoded, slot))) => {
                        match resolve_chain_from_layout(&info, layout, decoded, *slot) {
                            Ok((chain_id, chains)) => {
                                resolved_chain = Some(chain_id);
                                chain_table_chains = chains;
                            }
                            Err(e) => chain_resolution_error = Some(e),
                        }
                    }
                    Some(Err(e)) => {
                        chain_resolution_error = Some(format!("Invalid file layout: {e}"))
                    }
                    None => {
                        chain_resolution_error = Some(format!(
                            "Inode {} not found in meta",
                            inode_id_input.unwrap_or(0)
                        ))
                    }
                },
                None => chain_resolution_error = Some(NO_META_NODE_ERROR.to_string()),
            }
        }
    }

    let layout = layout_attempt
        .as_ref()
        .and_then(|attempt| attempt.as_ref().ok())
        .map(|(_, decoded, _)| layout_from_decoded(decoded, track));
    let chunk_inode = display_inode.map(|inode| ChunkInode {
        id: inode_id(inode)
            .or(inode_id_input)
            .map(|id| format!("0x{id:016x}")),
        length_bytes: inode_length(file_value(inode)),
    });
    let chain_id = chain_id_input.or(resolved_chain);
    let chunk = ChunkInfo {
        chunk_id: parsed.raw_hex.clone(),
        canonical_chunk_id: parsed.raw_hex.clone(),
        inode_id: parsed.inode_id,
        track: parsed.track,
        chunk_number: parsed.chunk_num,
        chain_id,
        chain_resolution_error,
        inode: chunk_inode,
        layout,
        chain_table_chains,
    };
    let input = ChunkQueryInput {
        chunk_id: chunk_id_input,
        chain_id_input,
        track,
    };

    // No chain id could be obtained: mirror the page's result page (no error
    // status, structured resolution error, zero replicas).
    let Some(chain_id) = chain_id else {
        return Ok(json_ok(ChunkQueryResponse {
            meta,
            input,
            chunk,
            replicas: Vec::new(),
        }));
    };
    let Some(chain) = info.chains.get(&chain_id.to_string()) else {
        return Err(ApiError::not_found(format!(
            "chain {chain_id} not found in routing info"
        )));
    };

    // One plan per chain target that is fully resolvable in routing info, in
    // chain order (indices stay those of the unfiltered chain, like the page).
    let total_targets = chain.targets.len();
    let plans: Vec<ReplicaPlan> = chain
        .targets
        .iter()
        .enumerate()
        .filter_map(|(index, chain_target)| {
            let target = info.targets.get(&chain_target.target_id.to_string())?;
            let node_id = target.node_id?;
            let node = info.nodes.get(&node_id.to_string())?;
            let endpoint = storage_serde_endpoint(node)?;
            Some(ReplicaPlan {
                target_id: chain_target.target_id,
                node_id,
                hostname: node.app.hostname.clone(),
                endpoint,
                disk_index: target.disk_index,
                role: replica_role(index, total_targets),
                public_state: components::public_state_str(&chain_target.public_state),
                local_state: components::local_state_str(&target.local_state),
            })
        })
        .collect();

    // Concurrent `queryChunk` per replica; failures are kept per replica.
    let canonical_chunk_id = parsed.raw_hex.clone();
    let responses = futures::future::join_all(plans.iter().map(|plan| {
        let client =
            hf3fs_client::NodeClient::with_shared_http(shared_http.clone(), plan.endpoint.clone())
                .with_auth(auth_token.clone());
        let chunk_id = canonical_chunk_id.clone();
        async move { client.query_chunk(chain_id, &chunk_id).await }
    }))
    .await;
    let replicas: Vec<(ReplicaPlan, Result<QueryChunkRsp, String>)> = plans
        .into_iter()
        .zip(responses)
        .map(|(plan, rsp)| (plan, rsp.map_err(|e| e.to_string())))
        .collect();

    // Optional checksum verification, one per replica that has a positive chunk
    // size (the page's Check-button condition) — mirrors
    // `handlers::handle_chunk_check`.
    let check_plans: Vec<CheckPlan> = if include_check {
        replicas
            .iter()
            .enumerate()
            .filter_map(|(replica_index, (plan, rsp))| {
                let rsp = rsp.as_ref().ok()?;
                let size = rsp.meta.as_ref().and_then(meta_value_size)?;
                if size == 0 {
                    return None;
                }
                Some(CheckPlan {
                    replica_index,
                    endpoint: plan.endpoint.clone(),
                    chain_ver: target_chain_ver(&rsp.target),
                    length: u32::try_from(size).unwrap_or(u32::MAX),
                })
            })
            .collect()
    } else {
        Vec::new()
    };
    let mut check_results: HashMap<usize, CheckResult> = HashMap::new();
    if !check_plans.is_empty() {
        // The existing chunk-check endpoint uses a dedicated 30s no-proxy client
        // instead of the 5s shared polling client; keep that timeout but build
        // the client once per request.
        let check_http = reqwest::Client::builder()
            .no_proxy()
            .timeout(Duration::from_secs(30))
            .build()
            .unwrap_or_else(|_| shared_http.clone());
        let results = futures::future::join_all(check_plans.iter().map(|plan| {
            let client = hf3fs_client::NodeClient::with_shared_http(
                check_http.clone(),
                plan.endpoint.clone(),
            )
            .with_auth(auth_token.clone());
            let chunk_id = canonical_chunk_id.clone();
            async move {
                client
                    .check_chunk(chain_id, plan.chain_ver, &chunk_id, plan.length)
                    .await
            }
        }))
        .await;
        for (plan, result) in check_plans.iter().zip(results) {
            check_results.insert(plan.replica_index, check_result(result));
        }
    }

    let replicas: Vec<ChunkReplica> = replicas
        .into_iter()
        .enumerate()
        .map(|(index, (plan, rsp))| {
            let (target, meta_value, error, check) = match rsp {
                Ok(rsp) => {
                    let size = rsp.meta.as_ref().and_then(meta_value_size).unwrap_or(0);
                    let check = ReplicaCheck {
                        available: size > 0,
                        chain_version: target_chain_ver(&rsp.target),
                        length_bytes: size,
                    };
                    (
                        rsp.target,
                        rsp.meta.unwrap_or(Value::Null),
                        None,
                        Some(check),
                    )
                }
                Err(e) => (Value::Null, Value::Null, Some(e), None),
            };
            ChunkReplica {
                target_id: plan.target_id,
                node_id: plan.node_id,
                hostname: plan.hostname,
                disk_index: plan.disk_index,
                role: plan.role,
                public_state: plan.public_state,
                local_state: plan.local_state,
                target,
                meta: meta_value,
                error,
                check,
                check_result: check_results.remove(&index),
            }
        })
        .collect();

    Ok(json_ok(ChunkQueryResponse {
        meta,
        input,
        chunk,
        replicas,
    }))
}

// ---------------------------------------------------------------------------
// Cached snapshot
// ---------------------------------------------------------------------------

/// Cluster config + cached routing snapshot used by the chunk endpoints.
struct ChunkCluster {
    cluster: ClusterInfo,
    /// `meta` object of the response (cluster name, time, routing freshness).
    meta: Meta,
    /// A clone of the routing snapshot, or the `503` describing why it is absent.
    routing: Result<RoutingInfo, ApiError>,
}

/// Load a cluster and snapshot its cached routing info under one short read
/// lock; no lock is held afterwards, so the RPCs below never block a refresh.
async fn chunk_cluster(state: &WrappedState, name: &str) -> Result<ChunkCluster, ApiError> {
    let cluster = load_cluster(state, name).await?;
    let (meta, routing) = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        let meta = super::meta(&cluster, entry);
        let routing = routing_info_of(entry).map(|info| info.clone());
        (meta, routing)
    };
    Ok(ChunkCluster {
        cluster,
        meta,
        routing,
    })
}

/// HTTP auth for node RPCs and the separate meta-service token.
fn auth_tokens(cluster: &ClusterInfo) -> (String, String) {
    (
        cluster.node_auth_token().to_string(),
        cluster.meta_token.clone(),
    )
}

// ---------------------------------------------------------------------------
// Endpoint discovery
// ---------------------------------------------------------------------------

/// Endpoint of the first `service`-providing service group, normalized from
/// `rdma://` to `http://` (same as `state::normalize_endpoint_pub`).
fn serde_endpoint(node: &NodeInfo, service: &str) -> Option<String> {
    node.app
        .service_groups
        .iter()
        .find(|group| group.services.iter().any(|s| s == service))
        .and_then(|group| group.endpoints.first())
        .map(|endpoint| normalize_endpoint_pub(endpoint))
        .filter(|endpoint| !endpoint.is_empty())
}

/// First meta node with a `MetaSerde` endpoint. Ties (multiple meta nodes) are
/// broken by ascending numeric node id so the API is deterministic; the HTML
/// handler picks an arbitrary node because it iterates the routing-info map.
fn meta_serde_endpoint(info: &RoutingInfo) -> Option<String> {
    let mut nodes: Vec<(u32, &NodeInfo)> = info
        .nodes
        .iter()
        .filter(|(_, node)| node.node_type == NodeType::Meta)
        .map(|(key, node)| (key.parse::<u32>().unwrap_or(u32::MAX), node))
        .collect();
    nodes.sort_by_key(|(node_id, _)| *node_id);
    nodes
        .into_iter()
        .find_map(|(_, node)| serde_endpoint(node, "MetaSerde"))
}

fn storage_serde_endpoint(node: &NodeInfo) -> Option<String> {
    serde_endpoint(node, "StorageSerde")
}

// ---------------------------------------------------------------------------
// Inode / layout helpers
// ---------------------------------------------------------------------------

/// The file payload of a MetaSerde inode: `{type:{type:"File",value:{...}}}` →
/// `value`; anything else (already unwrapped, directory, ...) is returned as is.
fn file_value(inode: &Value) -> &Value {
    inode
        .get("type")
        .and_then(|t| t.get("value"))
        .unwrap_or(inode)
}

/// `InodeId` is a readable JSON string (`"0x…"`) in MetaSerde responses; accept
/// a plain number too.
fn inode_id(inode: &Value) -> Option<u64> {
    match inode.get("id")? {
        Value::String(raw) => u64::from_str_radix(raw.trim_start_matches("0x"), 16).ok(),
        Value::Number(number) => number.as_u64(),
        _ => None,
    }
}

/// `File.length` is a plain `u64`; tolerate a `VersionedLength`-style
/// `{value:N}` wrapper as well.
fn inode_length(file: &Value) -> Option<u64> {
    match file.get("length")? {
        Value::Number(number) => number.as_u64(),
        Value::Object(_) => file
            .get("length")
            .and_then(|length| length.get("value"))
            .and_then(Value::as_u64),
        _ => None,
    }
}

/// `offset / chunkSize` cast to `u32`, exactly like the page (`as u32`).
fn chunk_index(offset: u64, chunk_size: u64) -> u32 {
    (offset / chunk_size) as u32
}

fn num(value: &Value, key: &str) -> u64 {
    value.get(key).and_then(Value::as_u64).unwrap_or(0)
}

/// Structured chunk layout from the raw MetaSerde layout JSON (primary layout of
/// a `stat`, or a track-selected `layout`/`secondaryLayout` object).
fn layout_from_raw(layout: &Value) -> ChunkLayout {
    ChunkLayout {
        table_id: num(layout, "tableId"),
        table_version: num(layout, "tableVersion"),
        chunk_size_bytes: num(layout, "chunkSize"),
        stripe_size: num(layout, "stripeSize"),
        stripe_quota_chunks: num(layout, "stripeQuotaChunks"),
        stripe_growth_factor: num(layout, "stripeGrowthFactor"),
        version: num(layout, "version"),
    }
}

/// Structured chunk layout from a decoded [`InodeLayout`]. The layout version is
/// not part of the typed layout (it is the chunk track used to select it).
fn layout_from_decoded(layout: &InodeLayout, version: u16) -> ChunkLayout {
    ChunkLayout {
        table_id: u64::from(layout.table_id),
        table_version: u64::from(layout.table_version),
        chunk_size_bytes: layout.chunk_size,
        stripe_size: u64::from(layout.stripe_size),
        stripe_quota_chunks: u64::from(layout.stripe_quota_chunks),
        stripe_growth_factor: u64::from(layout.stripe_growth_factor),
        version: u64::from(version),
    }
}

/// Select the immutable layout for `track` and decode it, returning the raw
/// layout JSON (needed for its `chains` descriptor), the typed layout and the
/// chunk's stripe slot.
fn decode_layout<'a>(
    file: &'a Value,
    track: u16,
    chunk_num: u32,
) -> Result<(&'a Value, InodeLayout, usize), String> {
    let layout = select_chunk_layout(file, track)?;
    let (decoded, slot) = parse_chunk_layout(layout, u64::from(chunk_num))?;
    Ok((layout, decoded, slot))
}

// ---------------------------------------------------------------------------
// Chain resolution
// ---------------------------------------------------------------------------

/// Map the chunk's stripe slot to a chain id through the inode layout's chain
/// table, mirroring `handlers::handle_chunks`:
///
/// * exact `chainTables[tableId][tableVersion]`, falling back to the table's
///   latest version when the exact version is absent;
/// * `chains:{type:"ChainRange", value:{baseIndex,seed}}` → `gcc10_shuffle`d
///   range (`hf3fs_client::expand_chain_range`) indexed by the stripe slot;
///   `chains:{type:"ChainList", value:{chainIndexes}}` → direct array lookup;
/// * the 1-based chain index is reduced like the C++ routing info does:
///   `chains[(index - 1) % chains.len()]`.
///
/// Returns the resolved chain id and the chain table's full chain list.
fn resolve_chain_from_layout(
    info: &RoutingInfo,
    layout: &Value,
    decoded: &InodeLayout,
    slot: usize,
) -> Result<(u32, Vec<u32>), String> {
    let table_id = decoded.table_id;
    let stripe_size = decoded.stripe_size as usize;
    let table_version = decoded.table_version;
    let chains_json = layout.get("chains");
    let unresolved = || format!("Could not resolve chain from table {table_id} stripe {slot}");

    let chain_table = info
        .chain_tables
        .get(&table_id.to_string())
        .and_then(|versions| {
            versions
                .get(&table_version.to_string())
                .or_else(|| components::get_latest_chain_table(versions))
        })
        .ok_or_else(unresolved)?;

    let chain_index: usize = match chains_json {
        Some(chains) if chains.get("type").and_then(Value::as_str) == Some("ChainRange") => {
            let value = chains.get("value");
            let base = value
                .and_then(|v| v.get("baseIndex"))
                .and_then(Value::as_u64)
                .unwrap_or(0) as usize;
            // `seed` is serialized as a signed int64; bit-cast negatives.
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
    if chain_index == 0 || chain_table.chains.is_empty() {
        return Err(unresolved());
    }
    let index = (chain_index - 1) % chain_table.chains.len();
    Ok((chain_table.chains[index], chain_table.chains.clone()))
}

// ---------------------------------------------------------------------------
// Replica / check helpers
// ---------------------------------------------------------------------------

/// One chain target that can be queried: its routing-info identity and the
/// resolved storage endpoint (never exposed in the response).
struct ReplicaPlan {
    target_id: u64,
    node_id: u32,
    hostname: String,
    endpoint: String,
    disk_index: Option<u32>,
    role: &'static str,
    public_state: &'static str,
    local_state: &'static str,
}

/// Role badge of a replica, as on the page (single-target chain ⇒ HEAD+TAIL).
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

struct CheckPlan {
    replica_index: usize,
    endpoint: String,
    chain_ver: u32,
    length: u32,
}

/// Chunk size from the raw `Result<ChunkMetadata>` envelope
/// (`{"value":{"size":N}}`; `{"error":…}` has no size).
fn meta_value_size(meta: &Value) -> Option<u64> {
    meta.get("value")
        .and_then(|value| value.get("size"))
        .and_then(Value::as_u64)
}

/// `vChainId.chainVer` of the raw `queryChunk` target object (default 0), the
/// version the page passes to the chunk-check endpoint.
fn target_chain_ver(target: &Value) -> u32 {
    target
        .get("vChainId")
        .and_then(|v| v.get("chainVer"))
        .and_then(Value::as_u64)
        .unwrap_or(0) as u32
}

/// Same response shape (and bitwise-NOT checksum convention) as
/// `handlers::handle_chunk_check`.
fn check_result(result: Result<(u32, String, u32), ClientError>) -> CheckResult {
    match result {
        Ok((length, checksum_type, checksum_value)) => CheckResult::Ok(CheckResultOk {
            ok: true,
            length,
            checksum_type,
            checksum_value: format!("0x{:08X}", !checksum_value),
        }),
        Err(e) => CheckResult::Failed(CheckResultFailed {
            ok: false,
            error: e.to_string(),
        }),
    }
}

/// Optional `u16` query parameter (`track`).
fn query_u16(query: &HashMap<String, String>, key: &str) -> Result<Option<u16>, ApiError> {
    match query.get(key).map(String::as_str) {
        Some(value) if !value.is_empty() => value
            .parse::<u16>()
            .map(Some)
            .map_err(|_| ApiError::bad_request(format!("invalid {key} '{value}'"))),
        _ => Ok(None),
    }
}

// ---------------------------------------------------------------------------
// Tests (pure helpers only — the handlers need live clusters)
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn routing_info() -> RoutingInfo {
        serde_json::from_value(json!({
            "routingInfoVersion": 7,
            "nodes": {
                "10": {
                    "type": "META",
                    "app": {
                        "hostname": "meta-10",
                        "serviceGroups": [{"services": ["MetaSerde"], "endpoints": ["rdma://10.0.0.10:8000"]}]
                    }
                },
                "2": {
                    "type": "META",
                    "app": {
                        "hostname": "meta-2",
                        "serviceGroups": [{"services": ["MetaSerde"], "endpoints": ["rdma://10.0.0.2:8000"]}]
                    }
                },
                "3": {
                    "type": "META",
                    "app": {"hostname": "meta-3", "serviceGroups": []}
                },
                "20": {
                    "type": "STORAGE",
                    "app": {
                        "hostname": "storage-20",
                        "serviceGroups": [{"services": ["StorageSerde"], "endpoints": ["rdma://10.0.0.20:9000"]}]
                    }
                }
            },
            "chainTables": {
                "5": {
                    "1": {"chainTableId": 5, "chainTableVersion": 1, "chains": [100, 101, 102], "desc": "v1"},
                    "2": {"chainTableId": 5, "chainTableVersion": 2, "chains": [200, 201], "desc": "v2"}
                }
            },
            "chains": {},
            "targets": {},
            "crEcMappings": {}
        }))
        .unwrap()
    }

    fn layout_value(chains: Value) -> Value {
        json!({
            "version": 1,
            "tableId": 5,
            "tableVersion": 1,
            "chunkSize": 524288,
            "stripeSize": 3,
            "stripeQuotaChunks": 0,
            "stripeGrowthFactor": 0,
            "chains": chains,
        })
    }

    #[test]
    fn meta_endpoint_is_deterministic_and_normalized() {
        let info = routing_info();
        assert_eq!(
            meta_serde_endpoint(&info).as_deref(),
            Some("http://10.0.0.2:8000")
        );
        assert_eq!(
            storage_serde_endpoint(&info.nodes["20"]).as_deref(),
            Some("http://10.0.0.20:9000")
        );
        assert_eq!(storage_serde_endpoint(&info.nodes["2"]), None);
    }

    #[test]
    fn chain_list_layout_resolves_through_table() {
        let info = routing_info();
        let layout =
            layout_value(json!({"type": "ChainList", "value": {"chainIndexes": [3, 1, 2]}}));
        let (decoded, slot) = parse_chunk_layout(&layout, 0).unwrap();
        let (chain_id, chains) = resolve_chain_from_layout(&info, &layout, &decoded, slot).unwrap();
        // chainIndexes[0] = 3 → (3 - 1) % 3 = 2 → 102; the full table is returned.
        assert_eq!(chain_id, 102);
        assert_eq!(chains, vec![100, 101, 102]);
    }

    #[test]
    fn chain_list_layout_falls_back_to_latest_table_version() {
        let info = routing_info();
        let mut layout =
            layout_value(json!({"type": "ChainList", "value": {"chainIndexes": [2, 1]}}));
        layout["tableVersion"] = json!(99);
        layout["stripeSize"] = json!(2);
        let (decoded, slot) = parse_chunk_layout(&layout, 0).unwrap();
        let (chain_id, chains) = resolve_chain_from_layout(&info, &layout, &decoded, slot).unwrap();
        // Latest version 2 has chains [200, 201]; index 2 → (2 - 1) % 2 = 1 → 201.
        assert_eq!(chain_id, 201);
        assert_eq!(chains, vec![200, 201]);
    }

    #[test]
    fn chain_range_layout_uses_shuffled_expansion() {
        let info = routing_info();
        let mut layout =
            layout_value(json!({"type": "ChainRange", "value": {"baseIndex": 1, "seed": 0}}));
        layout["stripeSize"] = json!(2);
        let (decoded, slot) = parse_chunk_layout(&layout, 0).unwrap();
        let expected_index = hf3fs_client::expand_chain_range(1, 2, 0)[slot];
        let expected_chain = [100, 101, 102][(expected_index - 1) % 3];
        let (chain_id, _) = resolve_chain_from_layout(&info, &layout, &decoded, slot).unwrap();
        assert_eq!(chain_id, expected_chain);
    }

    #[test]
    fn missing_or_unknown_chain_descriptor_is_a_resolution_error() {
        let info = routing_info();
        let layout = json!({
            "version": 1,
            "tableId": 5,
            "tableVersion": 1,
            "chunkSize": 524288,
            "stripeSize": 3,
        });
        let (decoded, slot) = parse_chunk_layout(&layout, 0).unwrap();
        let error = resolve_chain_from_layout(&info, &layout, &decoded, slot).unwrap_err();
        assert_eq!(error, "Could not resolve chain from table 5 stripe 0");

        let layout = layout_value(json!({"type": "ChainList", "value": {"chainIndexes": [0]}}));
        let error = resolve_chain_from_layout(&info, &layout, &decoded, 2).unwrap_err();
        assert_eq!(error, "Could not resolve chain from table 5 stripe 2");
    }

    #[test]
    fn layout_serializes_snake_case_response_keys() {
        let decoded = InodeLayout {
            table_id: 5,
            table_version: 2,
            chunk_size: 524288,
            stripe_size: 200,
            stripe_quota_chunks: 8,
            stripe_growth_factor: 4,
        };
        assert_eq!(
            serde_json::to_value(layout_from_decoded(&decoded, 3)).unwrap(),
            json!({
                "table_id": 5,
                "table_version": 2,
                "chunk_size_bytes": 524288,
                "stripe_size": 200,
                "stripe_quota_chunks": 8,
                "stripe_growth_factor": 4,
                "version": 3,
            })
        );
        assert_eq!(
            serde_json::to_value(layout_from_raw(&json!({"tableId": 5, "chunkSize": 4096})))
                .unwrap(),
            json!({
                "table_id": 5,
                "table_version": 0,
                "chunk_size_bytes": 4096,
                "stripe_size": 0,
                "stripe_quota_chunks": 0,
                "stripe_growth_factor": 0,
                "version": 0,
            })
        );
    }

    #[test]
    fn inode_helpers_accept_metas_serde_shapes() {
        let inode = json!({
            "id": "0x000000000000002a",
            "type": {"type": "File", "value": {
                "length": 4096,
                "layout": {"version": 3, "tableId": 5, "chunkSize": 524288, "stripeSize": 3},
            }},
        });
        assert_eq!(inode_id(&inode), Some(42));
        assert_eq!(inode_length(file_value(&inode)), Some(4096));
        let file = file_value(&inode);
        assert_eq!(num(file.get("layout").unwrap(), "version"), 3);

        // VersionedLength-ish wrapper and a non-File inode.
        assert_eq!(inode_length(&json!({"length": {"value": 7}})), Some(7));
        assert_eq!(inode_length(&json!({})), None);
        assert_eq!(inode_id(&json!({"id": 9})), Some(9));
        assert_eq!(inode_id(&json!({})), None);

        let stat = json!({"id": "0x2a", "type": {"type": "Directory", "value": null}});
        assert_eq!(inode_id(&stat), Some(42));
        assert_eq!(file_value(&stat), &Value::Null);
    }

    #[test]
    fn chunk_index_truncates_like_the_page() {
        assert_eq!(chunk_index(0, 524288), 0);
        assert_eq!(chunk_index(16 * 1024 * 1024, 512 * 1024), 32);
        // The page casts `offset / chunkSize` to u32; values past u32::MAX wrap.
        assert_eq!(chunk_index(u64::from(u32::MAX) * 524288, 524288), u32::MAX);
        assert_eq!(chunk_index((u64::from(u32::MAX) + 1) * 524288, 524288), 0);
    }

    #[test]
    fn mount_path_prefixes_are_rewritten() {
        fn cluster(name: &str) -> crate::state::ClusterInfo {
            crate::state::ClusterInfo {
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
            cluster("other_data_cluster"),
        ];
        let rewrite = |path: &str| crate::topology::rewrite_mount_path(path, &clusters);
        assert_eq!(
            rewrite("/example/test-cluster/user/file.bin"),
            "/user/file.bin"
        );
        assert_eq!(rewrite("/user/file.bin"), "/user/file.bin");
        assert_eq!(
            rewrite("/other/data-cluster/3fs-virt/user/file.bin"),
            "/user/file.bin"
        );
        assert_eq!(rewrite("/example-only"), "/example-only");
    }

    #[test]
    fn replica_roles_match_the_page_badges() {
        assert_eq!(replica_role(0, 1), "HEAD+TAIL");
        assert_eq!(replica_role(0, 2), "HEAD");
        assert_eq!(replica_role(1, 2), "TAIL");
        assert_eq!(replica_role(1, 3), "MIDDLE");
    }

    #[test]
    fn chunk_meta_and_target_helpers() {
        assert_eq!(meta_value_size(&json!({"value": {"size": 17}})), Some(17));
        assert_eq!(meta_value_size(&json!({"error": {"code": 1}})), None);
        assert_eq!(
            target_chain_ver(&json!({"vChainId": {"chainId": 100, "chainVer": 77}})),
            77
        );
        assert_eq!(target_chain_ver(&json!({})), 0);
        assert_eq!(
            serde_json::to_value(check_result(Ok((4096, "CRC32C".to_string(), 0x0000_0000))))
                .unwrap(),
            json!({"ok": true, "length": 4096, "checksum_type": "CRC32C", "checksum_value": "0xFFFFFFFF"})
        );
        assert_eq!(
            serde_json::to_value(check_result(Err(ClientError::Rpc {
                code: 5,
                error_type: "Meta".to_string(),
                msg: "boom".to_string(),
            })))
            .unwrap(),
            json!({"ok": false, "error": "RPC error (code=5): Meta - boom"})
        );
    }

    #[test]
    fn u16_query_parameter_validation() {
        let mut query = HashMap::new();
        assert_eq!(query_u16(&query, "track").unwrap(), None);
        query.insert("track".to_string(), String::new());
        assert_eq!(query_u16(&query, "track").unwrap(), None);
        query.insert("track".to_string(), "3".to_string());
        assert_eq!(query_u16(&query, "track").unwrap(), Some(3));
        query.insert("track".to_string(), "70000".to_string());
        assert!(query_u16(&query, "track").is_err());
    }

    #[test]
    fn routes_register_both_operations_and_their_schemas() {
        let document = routes().into_openapi();
        for path in [
            "/api/v1/clusters/{cluster}/chunks/resolve",
            "/api/v1/clusters/{cluster}/chunks/{chunk_id}",
        ] {
            let item = document
                .paths
                .paths
                .get(path)
                .unwrap_or_else(|| panic!("path {path} missing from the document"));
            assert!(item.get.is_some(), "GET operation missing for {path}");
            let params = &item.get.as_ref().unwrap().parameters;
            let names: Vec<&str> = params
                .iter()
                .flatten()
                .filter_map(|param| match param {
                    utoipa::openapi::RefOr::T(parameter) => Some(parameter.name.as_str()),
                    utoipa::openapi::RefOr::Ref(_) => None,
                })
                .collect();
            assert!(
                names.contains(&"cluster"),
                "cluster param missing for {path}"
            );
        }
        let components = document.components.expect("components are collected");
        for schema in [
            "ChunkResolveResponse",
            "ChunkResolveInput",
            "ResolvedInode",
            "ChunkQueryResponse",
            "ChunkQueryInput",
            "ChunkInfo",
            "ChunkInode",
            "ChunkLayout",
            "ChunkReplica",
            "ReplicaCheck",
            "CheckResult",
            "CheckResultOk",
            "CheckResultFailed",
            "Meta",
            "ErrorBody",
        ] {
            assert!(
                components.schemas.contains_key(schema),
                "schema {schema} missing from the document"
            );
        }
    }

    /// Cluster envelope with routing info unavailable (the only variable part of
    /// the shape; `Meta` is shared with the other API modules).
    fn sample_meta() -> Meta {
        Meta {
            cluster: "c1".to_string(),
            is_test: false,
            generated_at: "2026-01-02 03:04:05".to_string(),
            routing: None,
        }
    }

    fn sample_layout() -> ChunkLayout {
        ChunkLayout {
            table_id: 5,
            table_version: 2,
            chunk_size_bytes: 524288,
            stripe_size: 3,
            stripe_quota_chunks: 8,
            stripe_growth_factor: 4,
            version: 3,
        }
    }

    #[test]
    fn resolve_response_serializes_snake_case_keys() {
        let response = ChunkResolveResponse {
            meta: sample_meta(),
            input: ChunkResolveInput {
                path: "/user/f".to_string(),
                offset: 1_048_576,
            },
            inode: ResolvedInode {
                id: "0x000000000000002a".to_string(),
                length_bytes: Some(4096),
            },
            layout: sample_layout(),
            chunk_id: "00000000-00000000-0000002A-00000003".to_string(),
            cached: false,
        };
        assert_eq!(
            serde_json::to_value(response).unwrap(),
            json!({
                "meta": {
                    "cluster": "c1",
                    "is_test": false,
                    "generated_at": "2026-01-02 03:04:05",
                    "routing": null,
                },
                "input": {"path": "/user/f", "offset": 1_048_576},
                "inode": {"id": "0x000000000000002a", "length_bytes": 4096},
                "layout": {
                    "table_id": 5,
                    "table_version": 2,
                    "chunk_size_bytes": 524288,
                    "stripe_size": 3,
                    "stripe_quota_chunks": 8,
                    "stripe_growth_factor": 4,
                    "version": 3,
                },
                "chunk_id": "00000000-00000000-0000002A-00000003",
                "cached": false,
            })
        );
    }

    #[test]
    fn query_response_serializes_snake_case_keys() {
        let response = ChunkQueryResponse {
            meta: sample_meta(),
            input: ChunkQueryInput {
                chunk_id: "00000000-00000000-0000002A-00000003".to_string(),
                chain_id_input: None,
                track: 3,
            },
            chunk: ChunkInfo {
                chunk_id: "00000000-00000000-0000002A-00000003".to_string(),
                canonical_chunk_id: "00000000-00000000-0000002A-00000003".to_string(),
                inode_id: Some(42),
                track: Some(3),
                chunk_number: Some(0),
                chain_id: Some(100),
                chain_resolution_error: None,
                inode: Some(ChunkInode {
                    id: Some("0x000000000000002a".to_string()),
                    length_bytes: Some(4096),
                }),
                layout: Some(sample_layout()),
                chain_table_chains: vec![100, 101, 102],
            },
            replicas: vec![
                ChunkReplica {
                    target_id: 7,
                    node_id: 20,
                    hostname: "storage-20".to_string(),
                    disk_index: Some(1),
                    role: "HEAD",
                    public_state: "SERVING",
                    local_state: "NORMAL",
                    target: serde_json::json!({"vChainId": {"chainId": 100, "chainVer": 77}}),
                    meta: serde_json::json!({"value": {"size": 4096}}),
                    error: None,
                    check: Some(ReplicaCheck {
                        available: true,
                        chain_version: 77,
                        length_bytes: 4096,
                    }),
                    check_result: Some(CheckResult::Ok(CheckResultOk {
                        ok: true,
                        length: 4096,
                        checksum_type: "CRC32C".to_string(),
                        checksum_value: "0xFFFFFFFF".to_string(),
                    })),
                },
                ChunkReplica {
                    target_id: 8,
                    node_id: 21,
                    hostname: "storage-21".to_string(),
                    disk_index: None,
                    role: "TAIL",
                    public_state: "SERVING",
                    local_state: "NORMAL",
                    target: Value::Null,
                    meta: Value::Null,
                    error: Some("RPC error (code=5): boom".to_string()),
                    check: None,
                    check_result: None,
                },
            ],
        };
        assert_eq!(
            serde_json::to_value(response).unwrap(),
            json!({
                "meta": {
                    "cluster": "c1",
                    "is_test": false,
                    "generated_at": "2026-01-02 03:04:05",
                    "routing": null,
                },
                "input": {
                    "chunk_id": "00000000-00000000-0000002A-00000003",
                    "chain_id_input": null,
                    "track": 3,
                },
                "chunk": {
                    "chunk_id": "00000000-00000000-0000002A-00000003",
                    "canonical_chunk_id": "00000000-00000000-0000002A-00000003",
                    "inode_id": 42,
                    "track": 3,
                    "chunk_number": 0,
                    "chain_id": 100,
                    "chain_resolution_error": null,
                    "inode": {"id": "0x000000000000002a", "length_bytes": 4096},
                    "layout": {
                        "table_id": 5,
                        "table_version": 2,
                        "chunk_size_bytes": 524288,
                        "stripe_size": 3,
                        "stripe_quota_chunks": 8,
                        "stripe_growth_factor": 4,
                        "version": 3,
                    },
                    "chain_table_chains": [100, 101, 102],
                },
                "replicas": [
                    {
                        "target_id": 7,
                        "node_id": 20,
                        "hostname": "storage-20",
                        "disk_index": 1,
                        "role": "HEAD",
                        "public_state": "SERVING",
                        "local_state": "NORMAL",
                        "target": {"vChainId": {"chainId": 100, "chainVer": 77}},
                        "meta": {"value": {"size": 4096}},
                        "error": null,
                        "check": {"available": true, "chain_version": 77, "length_bytes": 4096},
                        "check_result": {
                            "ok": true,
                            "length": 4096,
                            "checksum_type": "CRC32C",
                            "checksum_value": "0xFFFFFFFF",
                        },
                    },
                    {
                        "target_id": 8,
                        "node_id": 21,
                        "hostname": "storage-21",
                        "disk_index": null,
                        "role": "TAIL",
                        "public_state": "SERVING",
                        "local_state": "NORMAL",
                        "target": null,
                        "meta": null,
                        "error": "RPC error (code=5): boom",
                        "check": null,
                        "check_result": null,
                    },
                ],
            })
        );
    }
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

/// `/api/v1` routes of this module, collected into the OpenAPI document by
/// `utoipa-axum`.
pub fn routes() -> utoipa_axum::router::OpenApiRouter<std::sync::Arc<crate::context::WrappedState>>
{
    use utoipa_axum::routes;
    utoipa_axum::router::OpenApiRouter::new()
        .routes(routes!(resolve))
        .routes(routes!(query))
}
