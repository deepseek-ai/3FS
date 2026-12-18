//! JSON API for file / blob topology (`/api/v1/clusters/{cluster}/file-topology`
//! and `/api/v1/clusters/{cluster}/blobs/{blob_id}`).
//!
//! These are the machine-readable counterparts of the HTML pages mounted at
//! `/{cluster}/file-topology` and `/{cluster}/blob`; both use the same live
//! inspection code in `crate::topology`. A full mount path that names another
//! configured cluster answers `307` to that cluster's endpoint.

use std::collections::HashMap;
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use serde::Serialize;
use utoipa::ToSchema;

use crate::api::schemas::Meta;
use crate::api::{
    json_ok, load_cluster, meta as meta_of, query_text, query_u32, routing_info as routing_of,
    ApiError, ApiResult,
};
use crate::context::WrappedState;
use crate::state::ClusterInfo;
use crate::topology::{self, BlobInspection, FileDistribution};
use crate::views::chunks::parse_size;

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// Echo of the `file-topology` query parameters.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct FileTopologyInput {
    /// File path as supplied by the caller.
    pub path: String,
    /// Optional byte offset used to resolve the chunk/blob at that position.
    pub offset: Option<u64>,
    /// Explicit chunk track (layout version), when supplied.
    pub track: Option<u16>,
}

/// `GET /api/v1/clusters/{cluster}/file-topology` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct FileTopologyResponse {
    pub meta: Meta,
    pub input: FileTopologyInput,
    /// Whole-file distribution: stat, layout, CR chains and node/disk placement.
    pub file: FileDistribution,
}

/// `GET /api/v1/clusters/{cluster}/blobs/{blob_id}` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct BlobResponse {
    pub meta: Meta,
    /// Canonical data-chunk id (the blob id).
    pub blob_id: String,
    /// Blob state: `CR`, `EC`, `ENCODING`, `ABSENT` or `UNKNOWN`.
    pub blob: BlobInspection,
}

// ---------------------------------------------------------------------------
// Cluster snapshot helpers
// ---------------------------------------------------------------------------

struct ClusterContext {
    cluster: ClusterInfo,
    meta: Meta,
    info: hf3fs_client::RoutingInfo,
}

async fn cluster_context(state: &WrappedState, name: &str) -> Result<ClusterContext, ApiError> {
    let cluster = load_cluster(state, name).await?;
    let (meta, info) = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        let meta = meta_of(&cluster, entry);
        let info = routing_of(entry).map(Clone::clone)?;
        (meta, info)
    };
    Ok(ClusterContext {
        cluster,
        meta,
        info,
    })
}

/// HTTP auth token for node RPCs and the separate MetaSerde user token.
fn auth_tokens(cluster: &ClusterInfo) -> (String, String) {
    (
        cluster.node_auth_token().to_string(),
        cluster.meta_token.clone(),
    )
}

/// Classify a live-inspection failure: user input problems are `400`, a path
/// that does not exist is `404`, and everything else is a downstream RPC error.
fn file_inspection_error(error: String) -> ApiError {
    let user_error = error.contains("not a regular file")
        || error.contains("invalid file layout")
        || error.contains("chunkSize is 0")
        || error.contains("overflows the 32-bit chunk index")
        || error.starts_with("invalid offset")
        || error.starts_with("invalid track");
    let not_found = error.contains("Meta::NotFound") || error.contains("not found in meta");
    if user_error {
        ApiError::bad_request(error)
    } else if not_found {
        ApiError::not_found(error)
    } else {
        ApiError::bad_gateway(error)
    }
}

fn offset_param(query: &HashMap<String, String>) -> Result<Option<u64>, ApiError> {
    match query.get("offset") {
        Some(raw) if !raw.trim().is_empty() => parse_size(raw)
            .map(Some)
            .map_err(|error| ApiError::bad_request(format!("invalid offset '{raw}': {error}"))),
        _ => Ok(None),
    }
}

fn track_param(query: &HashMap<String, String>) -> Result<Option<u16>, ApiError> {
    match query.get("track").map(String::as_str) {
        Some(value) if !value.is_empty() => value
            .parse::<u16>()
            .map(Some)
            .map_err(|_| ApiError::bad_request(format!("invalid track '{value}'"))),
        _ => Ok(None),
    }
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/file-topology` — whole-file distribution of
/// chunks over CR chains, nodes and disks.
///
/// One live `MetaSerde/stat` looks the path up (never cached); everything else
/// comes from the cached routing info. For the selected immutable layout, every
/// file chunk is mapped to its layout stripe slot (`InodeLayout::chain_slot`);
/// slots are resolved to CR chain ids through the layout's `chains` descriptor
/// (ChainRange / ChainList) and the chain table. The response contains the
/// per-slot chain mapping and chunk counts, and for every CR chain that holds
/// chunks its slots, chunk count and target placement (node / disk / role).
/// `track` overrides the primary layout version. `offset` is optional: when
/// supplied, the exact chunk/blob at that offset is included for drill-down
/// into `GET .../blobs/{blob_id}`. A full mount path naming another configured
/// cluster redirects (`307`) to that cluster; a path that does not name a
/// configured cluster is treated as a meta path.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/file-topology",
    tag = "Topology",
    summary = "Whole-file chunk distribution over CR chains, nodes and disks",
    description = "Resolves a file path through one live MetaSerde/stat RPC and maps the whole file onto its immutable layout: chunk counts per layout stripe slot, the CR chain every slot resolves to, and for every CR chain holding chunks its slots, chunk count and target placement (node, disk, role, state). No storage RPCs are issued. `offset` is optional (bare byte count or a `K|KiB|M|MiB|G|GiB|T|TiB` suffix) and adds the exact chunk id / blob id / chain at that position for drilling into the blob endpoints. `track` selects an immutable layout version instead of the file's primary layout. When the layout has a CR→EC mapping, `ec_placement` counts how many of the file's EC fragment chunks land on each (node, disk), sorted by count descending (derived from the mapping and routing info, not live probes). The path may be a meta path or a full mount path (`/<deployment>/<cluster-dir>[/3fs-virt]/...`); a full mount path naming another configured cluster answers `307 Temporary Redirect` to that cluster's endpoint (query preserved). Use `GET .../blobs/{blob_id}` for per-blob Data/Meta/GC chunk state, the inline BlobMeta and EC fragments.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("path" = String, Query, description = "File path: a meta path or a full mount path (`/<deployment>/<cluster-dir>[/3fs-virt]/...`). The mount prefix is stripped; a path naming another configured cluster redirects to that cluster."),
        ("offset" = Option<String>, Query, description = "Optional byte offset to resolve the exact chunk/blob at that position."),
        ("track" = Option<u16>, Query, description = "Chunk track (immutable layout version); defaults to the file's primary layout version."),
    ),
    responses(
        (status = 200, description = "Whole-file chunk/chain/node/disk distribution.", body = FileTopologyResponse),
        (status = 400, description = "Missing/invalid path, offset or track, or a non-file path.", body = crate::api::schemas::ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = crate::api::schemas::ErrorBody),
        (status = 307, description = "The path belongs to another configured cluster; the Location header points at the same query on that cluster.", body = crate::api::schemas::ErrorBody),
        (status = 404, description = "Unknown cluster.", body = crate::api::schemas::ErrorBody),
        (status = 502, description = "A meta / storage RPC failed.", body = crate::api::schemas::ErrorBody),
        (status = 503, description = "Routing info is not available yet or contains no meta node.", body = crate::api::schemas::ErrorBody),
    )
)]
pub async fn file_topology(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let path = query_text(&query, "path")
        .ok_or_else(|| ApiError::bad_request("missing required query parameter 'path'"))?
        .to_string();
    if let Some(response) =
        super::path_cluster_redirect(&state, &cluster_name, &path, "file-topology", &query).await?
    {
        return Ok(response);
    }
    let offset = offset_param(&query)?;
    let track = track_param(&query)?;
    let context = cluster_context(&state, &cluster_name).await?;
    let (auth_token, meta_token) = auth_tokens(&context.cluster);

    let clusters = state.app.list_clusters().await;
    let stat_path = topology::rewrite_mount_path(&path, &clusters);
    let file = topology::distribute_file(
        &state.app.http,
        &auth_token,
        &meta_token,
        &context.info,
        &stat_path,
        offset,
        track,
    )
    .await
    .map_err(file_inspection_error)?;

    Ok(json_ok(FileTopologyResponse {
        meta: context.meta,
        input: FileTopologyInput {
            path,
            offset,
            track,
        },
        file,
    }))
}

/// `GET /api/v1/clusters/{cluster}/blobs/{blob_id}` — chunk state of one blob.
///
/// Accepts any standard 16-byte file/blob chunk id (Data, Meta, GC or EC
/// fragment); it is normalized to the blob's DataChunk id. When `chain_id` is
/// omitted the CR chain is resolved through a live `MetaSerde/batchStat` of the
/// inode embedded in the id. The response reports the Data / Meta / GC chunk
/// metadata per replica, the decoded inline `BlobMeta` when the blob is EC, and
/// the EC fragment placement (chain, fragment index/kind, size, per-replica
/// state).
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/blobs/{blob_id}",
    tag = "Topology",
    summary = "Blob chunk state, inline BlobMeta and EC fragment placement",
    description = "Normalizes the id to a 16-byte blob id, resolves its CR chain (through meta `batchStat` unless `chain_id` is given), then probes the DataChunk (`0x00`), MetaChunk (`0x01`) and GcChunk (`0x02`) on that chain and, for EC blobs, every ECFragmentChunk (`0x03`) on the EC chains. The inline MetaChunk payload is decoded into the BlobMeta fields (original length, encoding, k+m, EC table/version/start, checksum, shuffle seed). Per-replica RPC failures are reported per replica and never turn the whole response into an error.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("blob_id" = String, Path, description = "Any 16-byte file/blob chunk id; normalized to the DataChunk id."),
        ("chain_id" = Option<u32>, Query, description = "Explicit CR chain id; auto-resolved through meta when omitted."),
    ),
    responses(
        (status = 200, description = "Blob chunk state and EC placement.", body = BlobResponse),
        (status = 400, description = "Invalid or non-standard chunk id.", body = crate::api::schemas::ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = crate::api::schemas::ErrorBody),
        (status = 404, description = "Unknown cluster.", body = crate::api::schemas::ErrorBody),
        (status = 502, description = "The meta chain-resolution RPC failed.", body = crate::api::schemas::ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = crate::api::schemas::ErrorBody),
    )
)]
pub async fn blob(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, blob_id_input)): Path<(String, String)>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    if !topology::is_standard_chunk_id(&blob_id_input) {
        return Err(ApiError::bad_request(format!(
            "invalid blob id '{blob_id_input}': expected a 16-byte dash-separated hex chunk id"
        )));
    }
    let chain_id = query_u32(&query, "chain_id")?;
    let context = cluster_context(&state, &cluster_name).await?;
    let (auth_token, meta_token) = auth_tokens(&context.cluster);

    let blob = topology::inspect_blob_by_id(
        &state.app.http,
        &auth_token,
        &meta_token,
        &context.info,
        &blob_id_input,
        chain_id,
    )
    .await
    .map_err(ApiError::bad_gateway)?;

    Ok(json_ok(BlobResponse {
        meta: context.meta,
        blob_id: blob.blob_id.clone(),
        blob,
    }))
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

/// `/api/v1` routes of this module.
pub fn routes() -> utoipa_axum::router::OpenApiRouter<std::sync::Arc<crate::context::WrappedState>>
{
    use utoipa_axum::routes;
    utoipa_axum::router::OpenApiRouter::new()
        .routes(routes!(file_topology))
        .routes(routes!(blob))
}
