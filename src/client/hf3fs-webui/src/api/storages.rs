//! Storages API: storage node list (with space and chunk-engine aggregates)
//! and storage node detail (disks + chunk engine usage).
//!
//! Both endpoints are served entirely from the background-polled caches
//! (`CachedClusterData::space_info` / `chunk_engine_usage` plus the cached
//! routing info); no storage RPC is issued while handling a request, exactly
//! like the HTML Storages pages. The cache read lock is only held while the
//! JSON is built (via [`cluster_scope`]), never across an `await`.
//!
//! Deterministic ordering:
//!
//! * list `items`: numeric node id ascending (ties are broken by the raw
//!   routing-info node key);
//! * list `disk_models`: `(manufacturer, firmware)` ascending;
//! * chunk-engine disk table `items`: node id ascending, then chunk-engine
//!   `disk_index` ascending (ties keep the node-reported order);
//! * list `summary.chunk_space_by_size` and detail `chunk_space_by_size`: chunk size
//!   ascending;
//! * detail `space.disks`: the node-reported vector order (`disk_index` is the
//!   position in that vector, matching the page); detail `chunk_engine.disks`:
//!   `disk_index` ascending.
//!
//! The cluster-wide chunk-engine disk table (every disk of every storage node)
//! is **not** embedded in the list response: it is unbounded and therefore
//! served by the paginated `GET .../chunk-engine/disks` endpoint. Both the list
//! and that endpoint carry the raw chunk-engine data only — no HTML, no
//! endpoints, no auth data.
//!
//! The list's `summary` and `disk_models` always describe **every**
//! routing-info-visible storage node, regardless of the query filters; the
//! filters only select which nodes appear in `items`/`total` (the HTML page
//! filters its tables client-side and never changes the server-rendered
//! aggregates either).

use std::collections::{BTreeMap, HashMap};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{
    ChunkEngineUsageBySize, ChunkEngineUsagePerDisk, DiskMediaType, NodeInfo, NodeType,
    RoutingInfo, SpaceInfo,
};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::state::{summarize_disk_errors, StorageNodeChunkEngineUsage, StorageNodeSpaceInfo};

use super::dto::{self, NodeDto, ReleaseVersionDto};
use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{
    cluster_scope, matches_ci, paginate, paging, path_id, query_u32, routing_info, ApiError,
    ApiResult, Paging,
};

/// Allowed values of the `status` filter (node status wire strings).
const NODE_STATUSES: &[&str] = &[
    "PRIMARY_MGMTD",
    "HEARTBEAT_CONNECTED",
    "HEARTBEAT_CONNECTING",
    "HEARTBEAT_FAILED",
    "DISABLED",
];

/// Allowed values of the `polling_status` filter.
const POLLING_STATUSES: &[&str] = &["CURRENT", "STALE", "UNAVAILABLE"];

/// Allowed values of the `disk_error_status` filter.
const DISK_ERROR_STATUSES: &[&str] = &["IO_FAILED", "NO_ERROR_REPORTED"];

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// One storage-node row of the storages list.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageNodeRow {
    pub node_id: u32,
    pub hostname: String,
    /// `STORAGE` (only storage nodes are listed).
    #[schema(value_type = String)]
    pub node_type: &'static str,
    /// Node status wire string.
    #[schema(value_type = String)]
    pub status: &'static str,
    /// Derived node state: at least one disk carries a critical target (the
    /// last SERVING replica of a multi-target chain, or a SERVING target of a
    /// `CRITICAL`/`UNSERVICEABLE` chain).
    pub critical: bool,
    /// Derived node-level local status: `CRITICAL` (a critical target lives
    /// on it), `SYNCING` (at least one target on it is syncing) or `OK`. The
    /// Disks page no longer lists storage nodes; the Nodes page shows disk
    /// status counts instead.
    #[schema(value_type = String)]
    pub local_status: &'static str,
    /// Number of disks in the derived `CRITICAL` state.
    pub critical_disks: usize,
    pub last_heartbeat: String,
    pub config_version: u64,
    /// Config status wire string.
    #[schema(value_type = String)]
    pub config_status: &'static str,
    pub release_version: ReleaseVersionDto,
    /// Number of disks in the last `spaceInfo` sample (0 when absent).
    pub disk_count: usize,
    /// Flagged chunk-engine disks; `null` when the node has no chunk-engine
    /// sample or has never been polled successfully.
    pub failed_disks: Option<usize>,
    /// `CURRENT`, `STALE` or `UNAVAILABLE`.
    #[schema(value_type = String)]
    pub polling_status: &'static str,
    pub total_capacity_bytes: u64,
    pub total_free_bytes: u64,
    /// `total_capacity_bytes - total_free_bytes` (saturating).
    pub total_used_bytes: u64,
    /// `total_used_bytes / total_capacity_bytes` in `0..=100` (0 without capacity).
    pub usage_pct: f64,
}

/// Cluster-wide chunk-engine I/O-failure coverage of the storages list.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageDiskErrorCounts {
    /// Chunk-engine disks reporting the disk-error flag.
    pub failed_disks: usize,
    /// Chunk-engine disks of nodes with a `CURRENT` or `STALE` sample.
    pub reported_disks: usize,
    /// Storage nodes whose chunk-engine sample is fresh.
    pub current_nodes: usize,
    /// Storage nodes whose last chunk-engine poll failed.
    pub stale_nodes: usize,
    /// Storage nodes without any chunk-engine sample yet.
    pub unavailable_nodes: usize,
}

/// One `chunk_space_by_size` row (cluster summary and node detail share it).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChunkSpaceBySizeRow {
    pub chunk_size_bytes: u64,
    pub allocated_bytes: u64,
    pub reserved_bytes: u64,
    /// `allocated_bytes - reserved_bytes` (chunk data, saturating).
    pub used_bytes: u64,
}

/// `chunk_space_total` of the storage node detail: the sum of exactly the sizes
/// present in `chunk_space_by_size`.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChunkSpaceTotal {
    pub allocated_bytes: u64,
    pub reserved_bytes: u64,
    pub used_bytes: u64,
}

/// One disk `(manufacturer, firmware)` group of the storages list.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct DiskModelRow {
    pub manufacturer: String,
    /// Disk media type (`SSD`, `HDD` or `UNKNOWN` for older servers).
    pub media_type: String,
    pub firmware: String,
    pub disk_count: usize,
}

/// One `usage_by_size` entry of a chunk-engine disk.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct UsageBySizeRow {
    pub chunk_size_bytes: u64,
    pub allocated_bytes: u64,
    pub reserved_bytes: u64,
    pub groups_full: u64,
    pub groups_active: u64,
    pub groups_empty: u64,
}

/// One row of the paginated chunk-engine disk table (raw chunk-engine data
/// plus the owning node).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageChunkEngineDiskRow {
    pub node_id: u32,
    pub hostname: String,
    pub disk_index: u32,
    /// `IO_FAILED` or `NO_ERROR_REPORTED`.
    #[schema(value_type = String)]
    pub disk_error_status: &'static str,
    /// Disk carries a critical target.
    pub critical: bool,
    /// Capacity of the `spaceInfo` disk at this `disk_index` (0 when unknown).
    pub capacity_bytes: u64,
    pub allocated_bytes: u64,
    pub reserved_bytes: u64,
    /// `allocated_bytes / capacity_bytes * 100` (0 when the capacity is unknown).
    pub usage_pct: f64,
    pub usage_by_size: Vec<UsageBySizeRow>,
    /// `CURRENT`, `STALE` or `UNAVAILABLE`.
    #[schema(value_type = String)]
    pub polling_status: &'static str,
    pub fetched_at: String,
}

/// One row of the detail's `chunk_engine.disks` (same shape as the chunk-engine
/// disk table row minus `node_id`/`hostname`).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChunkEngineDiskRow {
    pub disk_index: u32,
    /// `IO_FAILED` or `NO_ERROR_REPORTED`.
    #[schema(value_type = String)]
    pub disk_error_status: &'static str,
    /// Disk carries a critical target.
    pub critical: bool,
    /// Capacity of the `spaceInfo` disk at this `disk_index` (0 when unknown).
    pub capacity_bytes: u64,
    pub allocated_bytes: u64,
    pub reserved_bytes: u64,
    /// `allocated_bytes / capacity_bytes * 100` (0 when the capacity is unknown).
    pub usage_pct: f64,
    pub usage_by_size: Vec<UsageBySizeRow>,
    /// `CURRENT`, `STALE` or `UNAVAILABLE`.
    #[schema(value_type = String)]
    pub polling_status: &'static str,
    pub fetched_at: String,
}

/// One disk of the detail's `space.disks` (node-reported vector order).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct SpaceDiskRow {
    /// Position in the node-reported `spaceInfo` vector.
    pub disk_index: usize,
    pub path: String,
    /// Disk media type (`SSD`, `HDD` or `UNKNOWN` for older servers).
    pub media_type: String,
    /// Zero-based index of the last matching rule in
    /// `server.storage.user_qos.disk_rules`; `null` when no rule matched or the
    /// storage server does not report it.
    pub qos_rule_index: Option<u32>,
    /// Disk carries a critical target.
    pub critical: bool,
    pub capacity_bytes: u64,
    pub free_bytes: u64,
    pub available_bytes: u64,
    /// `capacity_bytes - free_bytes` (saturating).
    pub used_bytes: u64,
    /// `used_bytes / capacity_bytes` in `0..=100` (0 without capacity).
    pub usage_pct: f64,
    pub manufacturer: String,
    pub firmware: String,
    pub target_ids: Vec<u64>,
}

/// The `space` object of the storage node detail: the last `spaceInfo` sample.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageSpace {
    /// Time of the last successful sample (`""` when never fetched).
    pub fetched_at: String,
    /// Error from the last fetch attempt, cleared on success.
    pub last_error: Option<String>,
    pub disk_count: usize,
    pub total_capacity_bytes: u64,
    pub total_free_bytes: u64,
    /// `total_capacity_bytes - total_free_bytes` (saturating).
    pub total_used_bytes: u64,
    /// `total_used_bytes / total_capacity_bytes` in `0..=100` (0 without capacity).
    pub usage_pct: f64,
    pub disks: Vec<SpaceDiskRow>,
}

/// The `chunk_engine` object of the storage node detail.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageChunkEngine {
    /// Time of the last successful sample (`""` when never fetched).
    pub fetched_at: String,
    /// Error from the last poll attempt, cleared on success.
    pub last_error: Option<String>,
    /// `CURRENT`, `STALE` or `UNAVAILABLE`.
    #[schema(value_type = String)]
    pub polling_status: &'static str,
    pub disks: Vec<ChunkEngineDiskRow>,
}

/// Storage-specific part of a node detail: `{space, chunk_engine,
/// chunk_space_by_size, chunk_space_total}`.
///
/// This is embedded by both `GET .../storages/{node_id}` (next to `node`) and
/// `GET .../nodes/{node_id}` (under `storage` for `STORAGE` nodes).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageDetailBlock {
    pub space: StorageSpace,
    pub chunk_engine: StorageChunkEngine,
    /// Per-chunk-size allocation of this node, ascending chunk size, sizes
    /// without allocated bytes omitted.
    pub chunk_space_by_size: Vec<ChunkSpaceBySizeRow>,
    /// The sum of exactly the `chunk_space_by_size` rows.
    pub chunk_space_total: ChunkSpaceTotal,
}

/// Cluster-wide aggregates of the storages list.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageListSummary {
    pub disk_errors: StorageDiskErrorCounts,
    /// Cluster-wide per-chunk-size allocation over the visible storage nodes
    /// with a chunk-engine sample (ascending chunk size).
    pub chunk_space_by_size: Vec<ChunkSpaceBySizeRow>,
}

/// `GET /api/v1/clusters/{cluster}/storages` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageListResponse {
    pub meta: Meta,
    /// Number of storage nodes matching the filters (before pagination).
    pub total: usize,
    pub offset: usize,
    pub limit: usize,
    pub items: Vec<StorageNodeRow>,
    /// Aggregates over **every** routing-info-visible storage node, regardless
    /// of the query filters.
    pub summary: StorageListSummary,
    /// Disk models of every visible storage node, ordered by
    /// `(manufacturer, firmware)` ascending.
    pub disk_models: Vec<DiskModelRow>,
}

/// `GET /api/v1/clusters/{cluster}/chunk-engine/disks` response.
///
/// The paginated cluster-wide chunk-engine disk table: every disk of every
/// storage node with a chunk-engine sample, node id then `disk_index`
/// ascending.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChunkEngineDiskListResponse {
    pub meta: Meta,
    /// Number of disks matching the filters (before pagination).
    pub total: usize,
    pub offset: usize,
    pub limit: usize,
    pub items: Vec<StorageChunkEngineDiskRow>,
}

/// `GET /api/v1/clusters/{cluster}/storages/{node_id}` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct StorageDetailResponse {
    pub meta: Meta,
    /// The shared node DTO.
    pub node: NodeDto,
    /// The last `spaceInfo` sample (zero-filled without one).
    pub space: StorageSpace,
    /// The last chunk-engine sample (`polling_status: "UNAVAILABLE"` without
    /// one; `disks` is never `null`).
    pub chunk_engine: StorageChunkEngine,
    pub chunk_space_by_size: Vec<ChunkSpaceBySizeRow>,
    pub chunk_space_total: ChunkSpaceTotal,
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/storages` — one row per storage node of the
/// cached routing info plus the cluster-wide disk-model, disk-error and
/// chunk-space aggregates shown on the Disks page.
///
/// Served entirely from the background-polled caches; no storage RPC is issued
/// while handling a request. A node without a cached `spaceInfo` sample has
/// zero disk/capacity totals, and a node without a chunk-engine sample has
/// `failed_disks: null` and `polling_status: "UNAVAILABLE"`.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/storages",
    tag = "Storages",
    summary = "Storage nodes with disk and chunk-engine aggregates",
    description = "One row per storage node of the cached routing info plus the cluster-wide disk-model, disk-error and chunk-space aggregates shown on the Disks page. The query filters only select the paginated `items`/`total`; `summary` and `disk_models` always describe every routing-info-visible storage node. The unbounded cluster-wide chunk-engine disk table is not part of this response; use GET .../chunk-engine/disks for it. No storage RPC is issued: everything comes from the background-polled spaceInfo / chunk-engine caches. Ordering: `items` by numeric node id ascending (ties by raw routing-info key), `disk_models` by (manufacturer, firmware), `summary.chunk_space_by_size` by chunk size ascending with sizes without allocated bytes omitted.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("hostname" = Option<String>, Query, description = "Case-insensitive hostname substring (trimmed)."),
        ("status" = Option<String>, Query, description = "Exact node status wire string: PRIMARY_MGMTD, HEARTBEAT_CONNECTED, HEARTBEAT_CONNECTING, HEARTBEAT_FAILED or DISABLED."),
        ("polling_status" = Option<String>, Query, description = "CURRENT, STALE or UNAVAILABLE (a node without a chunk-engine sample is UNAVAILABLE)."),
        ("disk_error_status" = Option<String>, Query, description = "IO_FAILED (at least one chunk-engine disk with the error flag) or NO_ERROR_REPORTED (at least one disk without it)."),
        ("offset" = Option<usize>, Query, description = "Zero-based row offset (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "Storage node page and cluster-wide aggregates.", body = StorageListResponse),
        (status = 400, description = "Invalid filter or paging parameter.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn list(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let page = paging(&query)?;
        let filters = parse_filters(&query)?;
        let info = routing_info(entry)?;
        let health = super::chain_health(entry)?;

        // The cache entry exists whenever routing info does; the empty maps are
        // only a total fallback so the aggregation helpers can take plain refs.
        let empty_space_info = HashMap::new();
        let empty_ce_usage = HashMap::new();
        let space_info = entry
            .map(|entry| &entry.space_info)
            .unwrap_or(&empty_space_info);
        let ce_usage = entry
            .map(|entry| &entry.chunk_engine_usage)
            .unwrap_or(&empty_ce_usage);

        let nodes = storage_nodes(info);

        // Filtered rows (the page filters client-side; here the filters select
        // the paginated node rows only).
        let mut rows: Vec<StorageNodeRow> = Vec::new();
        for (node_id, node) in &nodes {
            let ce = ce_usage.get(node_id);
            if !filters.matches(node, ce) {
                continue;
            }
            rows.push(storage_node_row(
                *node_id,
                node,
                space_info.get(node_id),
                ce,
                health,
            ));
        }
        let (total, page_items) = paginate(rows, page);

        let disk_errors = summarize_disk_errors(info, ce_usage);
        let summary = StorageListSummary {
            disk_errors: StorageDiskErrorCounts {
                failed_disks: disk_errors.failed_disks,
                reported_disks: disk_errors.reported_disks,
                current_nodes: disk_errors.current_nodes,
                stale_nodes: disk_errors.stale_nodes,
                unavailable_nodes: disk_errors.unavailable_nodes,
            },
            chunk_space_by_size: chunk_space_rows(&chunk_space_by_size(&nodes, ce_usage)),
        };

        Ok(StorageListResponse {
            meta: meta_of(cluster, entry),
            total,
            offset: page.offset,
            limit: page.limit,
            items: page_items,
            summary,
            disk_models: disk_models(&nodes, space_info),
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/storages/{node_id}` — storage node detail:
/// the shared node DTO plus disk (`spaceInfo`) and chunk-engine samples.
///
/// A node without a cached `spaceInfo` sample yields a zero-filled `space`
/// object with an empty `disks` array and an empty `fetched_at`; a node without
/// a chunk-engine sample yields `polling_status: "UNAVAILABLE"` and an empty
/// `chunk_engine.disks` (never `null`), so clients always get the same shape.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/storages/{node_id}",
    tag = "Storages",
    summary = "Storage node detail: disks and chunk-engine usage",
    description = "The shared node DTO plus the cached spaceInfo and chunk-engine samples of one storage node, exactly as the storage detail page shows them. A node without a cached spaceInfo sample yields a zero-filled `space` object with empty `disks` and empty `fetched_at`; a node without a chunk-engine sample yields `polling_status: \"UNAVAILABLE\"` and an empty (never null) `chunk_engine.disks`. `chunk_space_by_size` is this node's per-chunk-size allocation (ascending, sizes without allocated bytes omitted) and `chunk_space_total` sums exactly those rows. No storage RPC is issued. Ordering: `space.disks` in the node-reported vector order (disk_index is that position), `chunk_engine.disks` by disk_index ascending.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("node_id" = u32, Path, description = "Numeric storage node id (routing-info node id)."),
    ),
    responses(
        (status = 200, description = "Storage node detail.", body = StorageDetailResponse),
        (status = 400, description = "node_id is not a numeric id.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster, node not in routing info, or node is not a STORAGE node.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, node_id_raw)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let node_id: u32 = path_id(&node_id_raw, "node id")?;
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let info = routing_info(entry)?;
        let health = super::chain_health(entry)?;

        let empty_space_info = HashMap::new();
        let empty_ce_usage = HashMap::new();
        let space_info = entry
            .map(|entry| &entry.space_info)
            .unwrap_or(&empty_space_info);
        let ce_usage = entry
            .map(|entry| &entry.chunk_engine_usage)
            .unwrap_or(&empty_ce_usage);

        let Some(node) = info.nodes.get(&node_id.to_string()) else {
            return Err(ApiError::not_found(format!(
                "storage node {node_id} not found"
            )));
        };
        if node.node_type != NodeType::Storage {
            return Err(ApiError::not_found(format!(
                "node {node_id} is not a storage node"
            )));
        }

        let StorageDetailBlock {
            space,
            chunk_engine,
            chunk_space_by_size,
            chunk_space_total,
        } = storage_detail_block(space_info, ce_usage, health, node_id);
        Ok(StorageDetailResponse {
            meta: meta_of(cluster, entry),
            node: dto::node_dto(node_id, node, health),
            space,
            chunk_engine,
            chunk_space_by_size,
            chunk_space_total,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/chunk-engine/disks` — paginated raw
/// chunk-engine disk table.
///
/// This is the unbounded cluster-wide table (every disk of every storage node
/// with a chunk-engine sample), so it is **not** embedded in the storages list
/// response; paginate it here instead. `capacity_bytes` is the capacity of the
/// `spaceInfo` disk at the chunk-engine `disk_index` position (0 when the
/// index is out of range or the node has no sample), exactly like the page's
/// usage bars.
///
/// Ordering: node id ascending, then chunk-engine `disk_index` ascending
/// (ties keep the node-reported order). Only rows passing every filter are
/// counted in `total`.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chunk-engine/disks",
    tag = "Storages",
    summary = "Paginated chunk-engine disk table",
    description = "The cluster-wide chunk-engine disk table (every disk of every storage node with a chunk-engine sample), served from the background-polled caches with no storage RPC. This table is unbounded, so it is not embedded in GET .../storages; it is paginated here instead (offset/limit, filters applied before pagination, total = number of matching disks). Ordering: node id ascending, then chunk-engine disk_index ascending. capacity_bytes is the spaceInfo disk capacity at the chunk-engine disk_index position (0 when unknown), matching the page's usage bars; polling_status and disk_error_status let the UI filter the table without fetching everything.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("node_id" = Option<u32>, Query, description = "Only disks of this storage node id (routing-info node id)."),
        ("disk_error_status" = Option<String>, Query, description = "IO_FAILED or NO_ERROR_REPORTED."),
        ("polling_status" = Option<String>, Query, description = "CURRENT, STALE or UNAVAILABLE."),
        ("offset" = Option<usize>, Query, description = "Zero-based row offset (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "Page of chunk-engine disks and metadata.", body = ChunkEngineDiskListResponse),
        (status = 400, description = "Invalid filter or paging parameter.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn chunk_engine_disks(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let page = paging(&query)?;
        let filters = ChunkEngineDiskFilters::parse(&query)?;
        let info = routing_info(entry)?;
        let health = super::chain_health(entry)?;

        let empty_space_info = HashMap::new();
        let empty_ce_usage = HashMap::new();
        let space_info = entry
            .map(|entry| &entry.space_info)
            .unwrap_or(&empty_space_info);
        let ce_usage = entry
            .map(|entry| &entry.chunk_engine_usage)
            .unwrap_or(&empty_ce_usage);

        let nodes = storage_nodes(info);
        let (total, items) =
            chunk_engine_disk_page(&nodes, space_info, ce_usage, health, &filters, page);
        Ok(ChunkEngineDiskListResponse {
            meta: meta_of(cluster, entry),
            total,
            offset: page.offset,
            limit: page.limit,
            items,
        })
    })
    .await
}

// ---------------------------------------------------------------------------
// Reusable storage detail block (also used by `api::nodes`)
// ---------------------------------------------------------------------------

/// Build the storage-specific part of a node detail: `{space, chunk_engine,
/// chunk_space_by_size, chunk_space_total}`.
///
/// This is the exact block `GET /storages/{node_id}` returns next to `node`
/// (and what `GET /nodes/{node_id}` embeds under `storage` for `STORAGE`
/// nodes). Pure and synchronous, so callers may invoke it while holding the
/// cache read lock. Deterministic ordering as documented on the module.
pub(crate) fn storage_detail_block(
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    health: &crate::chain_health::ChainHealth,
    node_id: u32,
) -> StorageDetailBlock {
    let space = space_info.get(&node_id);
    let ce = chunk_engine_usage.get(&node_id);
    let by_size = node_chunk_space(ce);
    StorageDetailBlock {
        space: space_block(space, health, node_id),
        chunk_engine: chunk_engine_block(space, ce, health, node_id),
        chunk_space_by_size: chunk_space_rows(&by_size),
        chunk_space_total: chunk_space_total(&by_size),
    }
}

// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

/// Query filters of the storages list; absent means "keep everything".
struct StorageFilters {
    /// Case-insensitive hostname substring (already lower-cased).
    hostname: Option<String>,
    status: Option<&'static str>,
    polling_status: Option<&'static str>,
    disk_error_status: Option<&'static str>,
}

impl StorageFilters {
    /// Whether a storage node passes every supplied filter.
    fn matches(&self, node: &NodeInfo, ce: Option<&StorageNodeChunkEngineUsage>) -> bool {
        if let Some(hostname) = &self.hostname {
            if !matches_ci(&node.app.hostname, hostname) {
                return false;
            }
        }
        if let Some(status) = self.status {
            if components::node_status_str(&node.status) != status {
                return false;
            }
        }
        if let Some(wanted) = self.polling_status {
            if polling_status(ce) != wanted {
                return false;
            }
        }
        if let Some(wanted) = self.disk_error_status {
            let found = ce
                .map(|ce| {
                    ce.disks
                        .iter()
                        .any(|disk| disk_error_status(disk) == wanted)
                })
                .unwrap_or(false);
            if !found {
                return false;
            }
        }
        true
    }
}

/// Parse and validate the list query filters.
fn parse_filters(query: &HashMap<String, String>) -> Result<StorageFilters, ApiError> {
    Ok(StorageFilters {
        hostname: query
            .get("hostname")
            .map(|raw| raw.trim())
            .filter(|raw| !raw.is_empty())
            .map(|raw| raw.to_lowercase()),
        status: parse_enum_filter(query, "status", NODE_STATUSES)?,
        polling_status: parse_enum_filter(query, "polling_status", POLLING_STATUSES)?,
        disk_error_status: parse_enum_filter(query, "disk_error_status", DISK_ERROR_STATUSES)?,
    })
}

/// Parse an optional enum query parameter, returning `400` with the allowed
/// values when it is not one of `allowed`.
fn parse_enum_filter(
    query: &HashMap<String, String>,
    key: &str,
    allowed: &[&'static str],
) -> Result<Option<&'static str>, ApiError> {
    let Some(raw) = query
        .get(key)
        .map(|raw| raw.trim())
        .filter(|raw| !raw.is_empty())
    else {
        return Ok(None);
    };
    match allowed.iter().copied().find(|value| *value == raw) {
        Some(value) => Ok(Some(value)),
        None => Err(ApiError::bad_request(format!(
            "invalid {key} '{raw}'; allowed values: {}",
            allowed.join(", ")
        ))),
    }
}

// ---------------------------------------------------------------------------
// Small shared derivations
// ---------------------------------------------------------------------------

/// Storage nodes of the cached routing info, ordered by numeric node id
/// ascending (ties by raw routing-info key, so the order never depends on
/// `HashMap` iteration). Node id keys are parsed the way the pages do it.
fn storage_nodes(info: &RoutingInfo) -> Vec<(u32, &NodeInfo)> {
    let mut entries: Vec<(&str, &NodeInfo)> = info
        .nodes
        .iter()
        .filter(|(_, node)| node.node_type == NodeType::Storage)
        .map(|(key, node)| (key.as_str(), node))
        .collect();
    entries.sort_by(|left, right| {
        dto::parse_node_id(left.0)
            .cmp(&dto::parse_node_id(right.0))
            .then_with(|| left.0.cmp(right.0))
    });
    entries
        .into_iter()
        .map(|(key, node)| (dto::parse_node_id(key), node))
        .collect()
}

/// Chunk-engine polling status of a node; `UNAVAILABLE` without a sample.
fn polling_status(ce: Option<&StorageNodeChunkEngineUsage>) -> &'static str {
    ce.map(StorageNodeChunkEngineUsage::polling_status)
        .unwrap_or("UNAVAILABLE")
}

/// Per-disk I/O-failure status (`NO_ERROR_REPORTED` also covers older servers
/// that omit the flag).
fn disk_error_status(disk: &ChunkEngineUsagePerDisk) -> &'static str {
    if disk.disk_error {
        "IO_FAILED"
    } else {
        "NO_ERROR_REPORTED"
    }
}

/// `(disk count, capacity, free)` of the last `spaceInfo` sample; zeroes when
/// the node has no sample yet.
fn space_totals(space: Option<&StorageNodeSpaceInfo>) -> (usize, u64, u64) {
    let Some(space) = space else {
        return (0, 0, 0);
    };
    let mut capacity = 0u64;
    let mut free = 0u64;
    for disk in &space.disks {
        capacity = capacity.saturating_add(disk.capacity);
        free = free.saturating_add(disk.free);
    }
    (space.disks.len(), capacity, free)
}

/// `failed_disks` of a list row: `null` when the node has no chunk-engine
/// sample or was never polled successfully, the flagged disk count otherwise.
fn failed_disks(ce: Option<&StorageNodeChunkEngineUsage>) -> Option<usize> {
    match ce {
        Some(ce) if ce.polling_status() != "UNAVAILABLE" => {
            Some(ce.disks.iter().filter(|disk| disk.disk_error).count())
        }
        _ => None,
    }
}

// ---------------------------------------------------------------------------
// List rows
// ---------------------------------------------------------------------------

/// One `StorageNodeRow` of the storages list.
fn storage_node_row(
    node_id: u32,
    node: &NodeInfo,
    space: Option<&StorageNodeSpaceInfo>,
    ce: Option<&StorageNodeChunkEngineUsage>,
    health: &crate::chain_health::ChainHealth,
) -> StorageNodeRow {
    let (disk_count, capacity, free) = space_totals(space);
    let used = capacity.saturating_sub(free);
    StorageNodeRow {
        node_id,
        hostname: node.app.hostname.clone(),
        node_type: components::node_type_str(&node.node_type),
        status: components::node_status_str(&node.status),
        critical: health.is_critical_node(node_id),
        local_status: health.node_local_status(node_id),
        critical_disks: health.critical_disk_count(node_id),
        last_heartbeat: node.last_heartbeat_ts.clone(),
        config_version: node.config_version,
        config_status: components::config_status_str(&node.config_status),
        release_version: ReleaseVersionDto::new(&node.app.release_version),
        disk_count,
        failed_disks: failed_disks(ce),
        polling_status: polling_status(ce),
        total_capacity_bytes: capacity,
        total_free_bytes: free,
        total_used_bytes: used,
        usage_pct: dto::usage_pct(used, capacity),
    }
}

/// Disk models of every visible storage node, grouped by
/// `(manufacturer, firmware)` in `BTreeMap` order (manufacturer then firmware).
fn disk_models(
    nodes: &[(u32, &NodeInfo)],
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> Vec<DiskModelRow> {
    let mut models: BTreeMap<(&str, &str), (DiskMediaType, usize)> = BTreeMap::new();
    for (node_id, _) in nodes {
        let Some(space) = space_info.get(node_id) else {
            continue;
        };
        for disk in &space.disks {
            let entry = models
                .entry((disk.manufacturer.as_str(), disk.firmware.as_str()))
                .or_insert((disk.media_type, 0));
            entry.1 += 1;
        }
    }
    models
        .into_iter()
        .map(
            |((manufacturer, firmware), (media_type, disk_count))| DiskModelRow {
                manufacturer: manufacturer.to_string(),
                media_type: components::disk_media_str(media_type).to_string(),
                firmware: firmware.to_string(),
                disk_count,
            },
        )
        .collect()
}

// ---------------------------------------------------------------------------
// Chunk-engine disk table
// ---------------------------------------------------------------------------

/// Query filters of the chunk-engine disk table endpoint; absent means "keep
/// everything".
#[derive(Debug, Default)]
struct ChunkEngineDiskFilters {
    /// Only disks of this storage node.
    node_id: Option<u32>,
    /// `CURRENT`, `STALE` or `UNAVAILABLE`.
    polling_status: Option<&'static str>,
    /// `IO_FAILED` or `NO_ERROR_REPORTED`.
    disk_error_status: Option<&'static str>,
}

impl ChunkEngineDiskFilters {
    fn parse(query: &HashMap<String, String>) -> Result<Self, ApiError> {
        Ok(Self {
            node_id: query_u32(query, "node_id")?,
            polling_status: parse_enum_filter(query, "polling_status", POLLING_STATUSES)?,
            disk_error_status: parse_enum_filter(query, "disk_error_status", DISK_ERROR_STATUSES)?,
        })
    }
}

/// One row of the chunk-engine disk table.
fn storage_chunk_engine_disk_row(
    node_id: u32,
    node: &NodeInfo,
    disk: &ChunkEngineUsagePerDisk,
    capacity_bytes: u64,
    polling_status: &'static str,
    fetched_at: &str,
    health: &crate::chain_health::ChainHealth,
) -> StorageChunkEngineDiskRow {
    let core = chunk_engine_disk_core(disk, capacity_bytes);
    StorageChunkEngineDiskRow {
        node_id,
        hostname: node.app.hostname.clone(),
        disk_index: core.disk_index,
        disk_error_status: core.disk_error_status,
        critical: health.is_critical_disk(node_id, core.disk_index),
        capacity_bytes: core.capacity_bytes,
        allocated_bytes: core.allocated_bytes,
        reserved_bytes: core.reserved_bytes,
        usage_pct: core.usage_pct,
        usage_by_size: core.usage_by_size,
        polling_status,
        fetched_at: fetched_at.to_string(),
    }
}

/// Filtered, paginated chunk-engine disk rows over the visible storage nodes.
///
/// `capacity_bytes` is the capacity of the `spaceInfo` disk at the chunk-engine
/// `disk_index` position (0 when out of range), exactly like the page's usage
/// bars. Rows are ordered by node id then `disk_index` ascending. Only the
/// requested page is materialized and only matching rows are counted, so a
/// filter on a small subset does not build the whole table.
fn chunk_engine_disk_page(
    nodes: &[(u32, &NodeInfo)],
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    ce_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    health: &crate::chain_health::ChainHealth,
    filters: &ChunkEngineDiskFilters,
    page: Paging,
) -> (usize, Vec<StorageChunkEngineDiskRow>) {
    let mut total = 0usize;
    let mut items = Vec::new();
    for (node_id, node) in nodes {
        if filters.node_id.is_some_and(|wanted| wanted != *node_id) {
            continue;
        }
        let Some(ce) = ce_usage.get(node_id) else {
            continue;
        };
        let polling = ce.polling_status();
        if filters
            .polling_status
            .is_some_and(|wanted| wanted != polling)
        {
            continue;
        }
        let capacities = disk_capacities(space_info.get(node_id));
        let mut disks: Vec<&ChunkEngineUsagePerDisk> = ce.disks.iter().collect();
        disks.sort_by_key(|disk| disk.disk_index);
        for disk in disks {
            if filters
                .disk_error_status
                .is_some_and(|wanted| wanted != disk_error_status(disk))
            {
                continue;
            }
            total += 1;
            if total > page.offset && items.len() < page.limit {
                items.push(storage_chunk_engine_disk_row(
                    *node_id,
                    node,
                    disk,
                    capacities
                        .get(disk.disk_index as usize)
                        .copied()
                        .unwrap_or(0),
                    polling,
                    &ce.fetched_at,
                    health,
                ));
            }
        }
    }
    (total, items)
}

// ---------------------------------------------------------------------------
// Detail blocks
// ---------------------------------------------------------------------------

/// `space` object of the storage detail: last `spaceInfo` sample, per-disk
/// rows in the node-reported vector order (`disk_index` = that position).
fn space_block(
    space: Option<&StorageNodeSpaceInfo>,
    health: &crate::chain_health::ChainHealth,
    node_id: u32,
) -> StorageSpace {
    let (disk_count, capacity, free) = space_totals(space);
    let used = capacity.saturating_sub(free);
    let disks: Vec<SpaceDiskRow> = space
        .map(|space| {
            space
                .disks
                .iter()
                .enumerate()
                .map(|(disk_index, disk)| {
                    space_disk_row(
                        disk_index,
                        disk,
                        health.is_critical_disk(node_id, disk_index as u32),
                    )
                })
                .collect()
        })
        .unwrap_or_default();
    StorageSpace {
        fetched_at: space
            .map(|space| space.fetched_at.clone())
            .unwrap_or_default(),
        last_error: space.and_then(|space| space.last_error.clone()),
        disk_count,
        total_capacity_bytes: capacity,
        total_free_bytes: free,
        total_used_bytes: used,
        usage_pct: dto::usage_pct(used, capacity),
        disks,
    }
}

/// One `SpaceDisk` row of the detail's `space.disks`.
fn space_disk_row(disk_index: usize, disk: &SpaceInfo, critical: bool) -> SpaceDiskRow {
    let used = disk.capacity.saturating_sub(disk.free);
    SpaceDiskRow {
        disk_index,
        path: disk.path.clone(),
        media_type: components::disk_media_str(disk.media_type).to_string(),
        qos_rule_index: disk.qos_rule_index,
        critical,
        capacity_bytes: disk.capacity,
        free_bytes: disk.free,
        available_bytes: disk.available,
        used_bytes: used,
        usage_pct: dto::usage_pct(used, disk.capacity),
        manufacturer: disk.manufacturer.clone(),
        firmware: disk.firmware.clone(),
        target_ids: disk.target_ids.clone(),
    }
}

/// `chunk_engine` object of the storage detail.
fn chunk_engine_block(
    space: Option<&StorageNodeSpaceInfo>,
    ce: Option<&StorageNodeChunkEngineUsage>,
    health: &crate::chain_health::ChainHealth,
    node_id: u32,
) -> StorageChunkEngine {
    StorageChunkEngine {
        fetched_at: ce.map(|ce| ce.fetched_at.clone()).unwrap_or_default(),
        last_error: ce.and_then(|ce| ce.last_error.clone()),
        polling_status: polling_status(ce),
        disks: chunk_engine_disk_rows(space, ce, health, node_id),
    }
}

/// `chunk_engine.disks` of the detail: same row shape as a chunk-engine disk
/// table row minus `node_id`/`hostname`, `disk_index` ascending.
fn chunk_engine_disk_rows(
    space: Option<&StorageNodeSpaceInfo>,
    ce: Option<&StorageNodeChunkEngineUsage>,
    health: &crate::chain_health::ChainHealth,
    node_id: u32,
) -> Vec<ChunkEngineDiskRow> {
    let Some(ce) = ce else {
        return Vec::new();
    };
    let capacities = disk_capacities(space);
    let polling = ce.polling_status();
    let mut disks: Vec<&ChunkEngineUsagePerDisk> = ce.disks.iter().collect();
    disks.sort_by_key(|disk| disk.disk_index);
    disks
        .into_iter()
        .map(|disk| {
            let core = chunk_engine_disk_core(
                disk,
                capacities
                    .get(disk.disk_index as usize)
                    .copied()
                    .unwrap_or(0),
            );
            ChunkEngineDiskRow {
                disk_index: core.disk_index,
                disk_error_status: core.disk_error_status,
                critical: health.is_critical_disk(node_id, core.disk_index),
                capacity_bytes: core.capacity_bytes,
                allocated_bytes: core.allocated_bytes,
                reserved_bytes: core.reserved_bytes,
                usage_pct: core.usage_pct,
                usage_by_size: core.usage_by_size,
                polling_status: polling,
                fetched_at: ce.fetched_at.clone(),
            }
        })
        .collect()
}

/// Fields shared by the list `chunk_engine_disks` rows and the detail
/// `chunk_engine.disks` rows. `usage_pct = Σ allocated / capacity * 100` (0 when
/// the capacity is unknown, i.e. the disk index is out of `spaceInfo` range).
struct ChunkEngineDiskCore {
    disk_index: u32,
    disk_error_status: &'static str,
    capacity_bytes: u64,
    allocated_bytes: u64,
    reserved_bytes: u64,
    usage_pct: f64,
    usage_by_size: Vec<UsageBySizeRow>,
}

fn chunk_engine_disk_core(
    disk: &ChunkEngineUsagePerDisk,
    capacity_bytes: u64,
) -> ChunkEngineDiskCore {
    let allocated: u64 = disk.usage_by_size.iter().map(|u| u.allocated_size).sum();
    let reserved: u64 = disk.usage_by_size.iter().map(|u| u.reserved_size).sum();
    ChunkEngineDiskCore {
        disk_index: disk.disk_index,
        disk_error_status: disk_error_status(disk),
        capacity_bytes,
        allocated_bytes: allocated,
        reserved_bytes: reserved,
        usage_pct: dto::usage_pct(allocated, capacity_bytes),
        usage_by_size: disk.usage_by_size.iter().map(usage_by_size_row).collect(),
    }
}

/// One `usage_by_size` entry, in the node-reported order.
fn usage_by_size_row(usage: &ChunkEngineUsageBySize) -> UsageBySizeRow {
    UsageBySizeRow {
        chunk_size_bytes: usage.chunk_size,
        allocated_bytes: usage.allocated_size,
        reserved_bytes: usage.reserved_size,
        groups_full: usage.full_groups,
        groups_active: usage.active_groups,
        groups_empty: usage.empty_groups,
    }
}

/// Capacities of the `spaceInfo` disks, indexed by vector position (the
/// chunk-engine `disk_index` is used as that position, as on the page).
fn disk_capacities(space: Option<&StorageNodeSpaceInfo>) -> Vec<u64> {
    space
        .map(|space| space.disks.iter().map(|disk| disk.capacity).collect())
        .unwrap_or_default()
}

// ---------------------------------------------------------------------------
// Chunk space by size
// ---------------------------------------------------------------------------

/// Add one node's per-size allocated/reserved sums to `totals`.
fn add_chunk_space(totals: &mut BTreeMap<u64, (u64, u64)>, ce: &StorageNodeChunkEngineUsage) {
    for disk in &ce.disks {
        for usage in &disk.usage_by_size {
            let entry = totals.entry(usage.chunk_size).or_insert((0, 0));
            entry.0 = entry.0.saturating_add(usage.allocated_size);
            entry.1 = entry.1.saturating_add(usage.reserved_size);
        }
    }
}

/// Drop sizes that currently hold no allocated bytes (configured-but-unused
/// chunk sizes never become rows, matching the page).
fn retain_allocated_sizes(totals: &mut BTreeMap<u64, (u64, u64)>) {
    totals.retain(|_, (allocated, _)| *allocated > 0);
}

/// Cluster-wide chunk-space totals over the visible storage nodes that have a
/// chunk-engine sample (last samples of stale nodes included, as on the page);
/// ascending chunk size, sizes without allocated bytes omitted.
fn chunk_space_by_size(
    nodes: &[(u32, &NodeInfo)],
    ce_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
) -> BTreeMap<u64, (u64, u64)> {
    let mut totals: BTreeMap<u64, (u64, u64)> = BTreeMap::new();
    for (node_id, _) in nodes {
        let Some(ce) = ce_usage.get(node_id) else {
            continue;
        };
        add_chunk_space(&mut totals, ce);
    }
    retain_allocated_sizes(&mut totals);
    totals
}

/// Per-chunk-size totals of a single node, same rules as the cluster-wide
/// version.
fn node_chunk_space(ce: Option<&StorageNodeChunkEngineUsage>) -> BTreeMap<u64, (u64, u64)> {
    let mut totals: BTreeMap<u64, (u64, u64)> = BTreeMap::new();
    if let Some(ce) = ce {
        add_chunk_space(&mut totals, ce);
    }
    retain_allocated_sizes(&mut totals);
    totals
}

/// Render per-size totals as `[{chunk_size_bytes, allocated_bytes, reserved_bytes,
/// used_bytes}]`; used = allocated − reserved (chunk data, saturating).
fn chunk_space_rows(totals: &BTreeMap<u64, (u64, u64)>) -> Vec<ChunkSpaceBySizeRow> {
    totals
        .iter()
        .map(|(chunk_size, (allocated, reserved))| ChunkSpaceBySizeRow {
            chunk_size_bytes: *chunk_size,
            allocated_bytes: *allocated,
            reserved_bytes: *reserved,
            used_bytes: allocated.saturating_sub(*reserved),
        })
        .collect()
}

/// `chunk_space_total` of the detail: sums exactly the sizes present in
/// `chunk_space_by_size` so the total always equals the sum of the per-size rows.
fn chunk_space_total(totals: &BTreeMap<u64, (u64, u64)>) -> ChunkSpaceTotal {
    let mut allocated = 0u64;
    let mut reserved = 0u64;
    for (size_allocated, size_reserved) in totals.values() {
        allocated = allocated.saturating_add(*size_allocated);
        reserved = reserved.saturating_add(*size_reserved);
    }
    ChunkSpaceTotal {
        allocated_bytes: allocated,
        reserved_bytes: reserved,
        used_bytes: allocated.saturating_sub(reserved),
    }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::Value;

    /// [`storage_detail_block`] as the JSON object clients receive.
    fn storage_detail_json(
        space_info: &HashMap<u32, StorageNodeSpaceInfo>,
        chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
        node_id: u32,
    ) -> Value {
        serde_json::to_value(storage_detail_block(
            space_info,
            chunk_engine_usage,
            &crate::chain_health::ChainHealth::default(),
            node_id,
        ))
        .expect("storage detail serializes")
    }

    fn storage_node() -> NodeInfo {
        NodeInfo {
            node_type: NodeType::Storage,
            ..Default::default()
        }
    }

    fn by_size(chunk_size: u64, allocated: u64, reserved: u64) -> ChunkEngineUsageBySize {
        ChunkEngineUsageBySize {
            chunk_size,
            allocated_size: allocated,
            reserved_size: reserved,
            ..Default::default()
        }
    }

    fn ce_usage(
        disks: Vec<ChunkEngineUsagePerDisk>,
        fetched_at: &str,
        last_error: Option<&str>,
    ) -> StorageNodeChunkEngineUsage {
        StorageNodeChunkEngineUsage {
            disks,
            fetched_at: fetched_at.to_string(),
            last_error: last_error.map(str::to_string),
        }
    }

    fn ce_disk(
        disk_index: u32,
        disk_error: bool,
        sizes: Vec<ChunkEngineUsageBySize>,
    ) -> ChunkEngineUsagePerDisk {
        ChunkEngineUsagePerDisk {
            disk_index,
            disk_error,
            usage_by_size: sizes,
            ..Default::default()
        }
    }

    fn space_sample(disks: Vec<SpaceInfo>) -> StorageNodeSpaceInfo {
        StorageNodeSpaceInfo {
            disks,
            fetched_at: "2026-01-01 00:00:00".to_string(),
            last_error: None,
        }
    }

    fn space_disk(path: &str, capacity: u64, free: u64) -> SpaceInfo {
        SpaceInfo {
            path: path.to_string(),
            capacity,
            free,
            ..Default::default()
        }
    }

    #[test]
    fn chunk_space_aggregates_visible_nodes_and_omits_unallocated_sizes() {
        let first = storage_node();
        let second = storage_node();
        let hidden = storage_node();
        let nodes = vec![(1u32, &first), (2u32, &second)];
        let usage = HashMap::from([
            (
                1,
                ce_usage(
                    vec![ce_disk(
                        0,
                        false,
                        vec![by_size(1 << 20, 100, 40), by_size(64 << 20, 0, 0)],
                    )],
                    "t1",
                    None,
                ),
            ),
            (
                2,
                // Stale samples still count toward the totals, like the page.
                ce_usage(
                    vec![ce_disk(0, false, vec![by_size(1 << 20, 50, 10)])],
                    "t2",
                    Some("poll failed"),
                ),
            ),
            // Node 3 is not in the visible list; its sample must be ignored.
            (
                3,
                ce_usage(
                    vec![ce_disk(0, false, vec![by_size(1 << 20, 999, 0)])],
                    "t3",
                    None,
                ),
            ),
        ]);

        let totals = chunk_space_by_size(&nodes, &usage);
        assert_eq!(totals.len(), 1, "unallocated sizes are omitted");
        assert_eq!(totals[&(1 << 20)], (150, 50));

        let rows = serde_json::to_value(chunk_space_rows(&totals)).expect("rows serialize");
        assert_eq!(rows.as_array().unwrap().len(), 1);
        assert_eq!(rows[0]["chunk_size_bytes"], 1 << 20);
        assert_eq!(rows[0]["allocated_bytes"], 150);
        assert_eq!(rows[0]["reserved_bytes"], 50);
        assert_eq!(rows[0]["used_bytes"], 100);
        assert_eq!(hidden.node_type, NodeType::Storage);
    }

    #[test]
    fn chunk_space_rows_are_sorted_by_chunk_size_ascending() {
        let node = storage_node();
        let nodes = vec![(1u32, &node)];
        let usage = HashMap::from([(
            1,
            ce_usage(
                vec![ce_disk(
                    0,
                    false,
                    vec![by_size(4 << 20, 1, 0), by_size(1 << 20, 1, 0)],
                )],
                "t",
                None,
            ),
        )]);

        let rows = serde_json::to_value(chunk_space_rows(&chunk_space_by_size(&nodes, &usage)))
            .expect("rows serialize");
        assert_eq!(rows[0]["chunk_size_bytes"], 1 << 20);
        assert_eq!(rows[1]["chunk_size_bytes"], 4 << 20);
    }

    #[test]
    fn chunk_space_total_equals_the_sum_of_the_per_size_rows() {
        let node = storage_node();
        let nodes = vec![(1u32, &node)];
        let usage = HashMap::from([(
            1,
            ce_usage(
                vec![ce_disk(
                    0,
                    false,
                    vec![by_size(1 << 20, 300, 100), by_size(4 << 20, 70, 20)],
                )],
                "t",
                None,
            ),
        )]);

        let by_size = chunk_space_by_size(&nodes, &usage);
        let total = serde_json::to_value(chunk_space_total(&by_size)).expect("total serializes");
        assert_eq!(total["allocated_bytes"], 370);
        assert_eq!(total["reserved_bytes"], 120);
        assert_eq!(total["used_bytes"], 250);
    }

    #[test]
    fn space_totals_and_row_usage_come_from_the_last_space_sample() {
        let node = storage_node();
        let space = space_sample(vec![
            space_disk("/data/0", 1000, 250),
            space_disk("/data/1", 500, 0),
        ]);

        assert_eq!(space_totals(None), (0, 0, 0));
        assert_eq!(space_totals(Some(&space)), (2, 1500, 250));

        let row = serde_json::to_value(storage_node_row(
            7,
            &node,
            Some(&space),
            None,
            &crate::chain_health::ChainHealth::default(),
        ))
        .expect("row serializes");
        assert_eq!(row["node_id"], 7);
        assert_eq!(row["node_type"], "STORAGE");
        assert_eq!(row["disk_count"], 2);
        assert_eq!(row["total_capacity_bytes"], 1500);
        assert_eq!(row["total_free_bytes"], 250);
        assert_eq!(row["total_used_bytes"], 1250);
        assert_eq!(row["usage_pct"], dto::usage_pct(1250, 1500));
        // No chunk-engine sample -> unknown failure count and polling status.
        assert!(row["failed_disks"].is_null());
        assert_eq!(row["polling_status"], "UNAVAILABLE");
    }

    #[test]
    fn failed_disks_is_null_without_a_successful_poll_and_a_count_otherwise() {
        let unavailable = ce_usage(vec![], "", Some("first poll failed"));
        assert_eq!(polling_status(Some(&unavailable)), "UNAVAILABLE");
        assert!(failed_disks(Some(&unavailable)).is_none());

        let current = ce_usage(
            vec![ce_disk(0, true, vec![]), ce_disk(1, false, vec![])],
            "t",
            None,
        );
        assert_eq!(polling_status(Some(&current)), "CURRENT");
        assert_eq!(failed_disks(Some(&current)), Some(1));

        // A stale sample keeps its last reported flags (0 when none failed).
        let stale = ce_usage(vec![ce_disk(0, false, vec![])], "t", Some("poll failed"));
        assert_eq!(polling_status(Some(&stale)), "STALE");
        assert_eq!(failed_disks(Some(&stale)), Some(0));
    }

    #[test]
    fn disk_models_are_grouped_and_ordered_by_manufacturer_then_firmware() {
        let node = storage_node();
        let nodes = vec![(1u32, &node)];
        let mut first = space_disk("/data/0", 100, 0);
        first.manufacturer = "beta".to_string();
        first.firmware = "fw2".to_string();
        first.media_type = DiskMediaType::HDD;
        let mut second = space_disk("/data/1", 100, 0);
        second.manufacturer = "alpha".to_string();
        second.firmware = "fw9".to_string();
        second.media_type = DiskMediaType::SSD;
        let mut third = space_disk("/data/2", 100, 0);
        third.manufacturer = "alpha".to_string();
        third.firmware = "fw9".to_string();
        third.media_type = DiskMediaType::SSD;
        let space_info = HashMap::from([(1u32, space_sample(vec![first, second, third]))]);

        let models =
            serde_json::to_value(disk_models(&nodes, &space_info)).expect("models serialize");
        assert_eq!(models.as_array().unwrap().len(), 2);
        assert_eq!(models[0]["manufacturer"], "alpha");
        assert_eq!(models[0]["media_type"], "SSD");
        assert_eq!(models[0]["firmware"], "fw9");
        assert_eq!(models[0]["disk_count"], 2);
        assert_eq!(models[1]["manufacturer"], "beta");
        assert_eq!(models[1]["media_type"], "HDD");
        assert_eq!(models[1]["firmware"], "fw2");
        assert_eq!(models[1]["disk_count"], 1);
    }

    fn all_disks_page() -> Paging {
        Paging {
            offset: 0,
            limit: 200,
        }
    }

    #[test]
    fn chunk_engine_disk_page_uses_the_space_disk_capacity_and_orders_by_disk_index() {
        let node = storage_node();
        let nodes = vec![(1u32, &node)];
        let space_info = HashMap::from([(
            1u32,
            space_sample(vec![
                space_disk("/data/0", 400, 0),
                space_disk("/data/1", 1000, 0),
            ]),
        )]);
        // Reported out of order; the row order must be disk_index ascending.
        let ce_usage = HashMap::from([(
            1u32,
            ce_usage(
                vec![
                    ce_disk(1, true, vec![by_size(1 << 20, 250, 50)]),
                    ce_disk(0, false, vec![by_size(1 << 20, 100, 0)]),
                    // disk index 5 has no `spaceInfo` disk -> capacity 0.
                    ce_disk(5, false, vec![]),
                ],
                "2026-01-02 03:04:05",
                None,
            ),
        )]);

        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &ChunkEngineDiskFilters::default(),
            all_disks_page(),
        );
        assert_eq!(total, 3);
        let rows = serde_json::to_value(&items).expect("rows serialize");
        assert_eq!(rows.as_array().unwrap().len(), 3);
        assert_eq!(rows[0]["disk_index"], 0);
        assert_eq!(rows[0]["capacity_bytes"], 400);
        assert_eq!(rows[0]["disk_error_status"], "NO_ERROR_REPORTED");
        assert_eq!(rows[0]["polling_status"], "CURRENT");
        assert_eq!(rows[0]["fetched_at"], "2026-01-02 03:04:05");
        assert_eq!(rows[0]["node_id"], 1);
        assert_eq!(rows[1]["disk_index"], 1);
        assert_eq!(rows[1]["capacity_bytes"], 1000);
        assert_eq!(rows[1]["disk_error_status"], "IO_FAILED");
        assert_eq!(rows[1]["allocated_bytes"], 250);
        assert_eq!(rows[1]["reserved_bytes"], 50);
        assert_eq!(rows[1]["usage_pct"], dto::usage_pct(250, 1000));
        assert_eq!(rows[2]["disk_index"], 5);
        assert_eq!(rows[2]["capacity_bytes"], 0);
        assert_eq!(rows[2]["usage_pct"], 0.0);
    }

    #[test]
    fn chunk_engine_disk_page_filters_and_paginates_before_materializing_rows() {
        let first = storage_node();
        let second = storage_node();
        // Already in display order (node id ascending), as `storage_nodes` returns it.
        let nodes = vec![(2u32, &first), (7u32, &second)];
        let space_info = HashMap::from([
            (
                2u32,
                space_sample(vec![space_disk("/a0", 100, 0), space_disk("/a1", 200, 0)]),
            ),
            (7u32, space_sample(vec![space_disk("/b0", 300, 0)])),
        ]);
        let ce_usage = HashMap::from([
            (
                2u32,
                // Reported out of order; stale sample keeps its last reported flags.
                ce_usage(
                    vec![ce_disk(1, false, vec![]), ce_disk(0, true, vec![])],
                    "t2",
                    Some("poll failed"),
                ),
            ),
            (7u32, ce_usage(vec![ce_disk(0, false, vec![])], "t7", None)),
        ]);

        // No filters: node id then disk index ascending, total counts every disk.
        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &ChunkEngineDiskFilters::default(),
            all_disks_page(),
        );
        assert_eq!(total, 3);
        let keys: Vec<(u32, u32)> = items
            .iter()
            .map(|row| (row.node_id, row.disk_index))
            .collect();
        assert_eq!(keys, vec![(2, 0), (2, 1), (7, 0)]);

        // Filters reduce `total` (filters are applied before pagination).
        let node_filter = ChunkEngineDiskFilters {
            node_id: Some(7),
            ..Default::default()
        };
        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &node_filter,
            all_disks_page(),
        );
        assert_eq!(total, 1);
        assert_eq!(
            items.iter().map(|row| row.node_id).collect::<Vec<_>>(),
            vec![7]
        );

        let failed_filter = ChunkEngineDiskFilters {
            disk_error_status: Some("IO_FAILED"),
            ..Default::default()
        };
        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &failed_filter,
            all_disks_page(),
        );
        assert_eq!(total, 1);
        assert_eq!((items[0].node_id, items[0].disk_index), (2, 0));

        let stale_filter = ChunkEngineDiskFilters {
            polling_status: Some("STALE"),
            ..Default::default()
        };
        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &stale_filter,
            all_disks_page(),
        );
        assert_eq!(total, 2);
        assert!(items
            .iter()
            .all(|row| row.node_id == 2 && row.polling_status == "STALE"));

        // Only the requested page is materialized, but `total` stays the filtered count.
        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &ChunkEngineDiskFilters::default(),
            Paging {
                offset: 1,
                limit: 1,
            },
        );
        assert_eq!(total, 3);
        assert_eq!(items.len(), 1);
        assert_eq!((items[0].node_id, items[0].disk_index), (2, 1));

        // Offset past the end: empty page, full total.
        let (total, items) = chunk_engine_disk_page(
            &nodes,
            &space_info,
            &ce_usage,
            &crate::chain_health::ChainHealth::default(),
            &ChunkEngineDiskFilters::default(),
            Paging {
                offset: 99,
                limit: 200,
            },
        );
        assert_eq!(total, 3);
        assert!(items.is_empty());
    }

    #[test]
    fn chunk_engine_disk_filters_parse_node_id_and_enum_values() {
        let query = HashMap::from([
            ("node_id".to_string(), "42".to_string()),
            ("polling_status".to_string(), "STALE".to_string()),
            ("disk_error_status".to_string(), "IO_FAILED".to_string()),
        ]);
        let filters = ChunkEngineDiskFilters::parse(&query).expect("filters parse");
        assert_eq!(filters.node_id, Some(42));
        assert_eq!(filters.polling_status, Some("STALE"));
        assert_eq!(filters.disk_error_status, Some("IO_FAILED"));

        // Blank values are ignored; invalid ones are a 400.
        let blank = ChunkEngineDiskFilters::parse(&HashMap::from([(
            "node_id".to_string(),
            "".to_string(),
        )]))
        .expect("blank node_id is ignored");
        assert_eq!(blank.node_id, None);
        let error = ChunkEngineDiskFilters::parse(&HashMap::from([(
            "node_id".to_string(),
            "not-a-number".to_string(),
        )]))
        .err()
        .expect("invalid node_id must be a 400");
        assert_eq!(error.status, axum::http::StatusCode::BAD_REQUEST);
    }

    #[test]
    fn usage_by_size_keeps_group_counts() {
        let mut sample = by_size(1 << 20, 10, 4);
        sample.full_groups = 3;
        sample.active_groups = 2;
        sample.empty_groups = 1;
        let row = serde_json::to_value(usage_by_size_row(&sample)).expect("row serializes");
        assert_eq!(row["chunk_size_bytes"], 1 << 20);
        assert_eq!(row["allocated_bytes"], 10);
        assert_eq!(row["reserved_bytes"], 4);
        assert_eq!(row["groups_full"], 3);
        assert_eq!(row["groups_active"], 2);
        assert_eq!(row["groups_empty"], 1);
    }

    #[test]
    fn storage_detail_block_has_all_keys_and_tolerates_missing_samples() {
        let value = storage_detail_json(&HashMap::new(), &HashMap::new(), 42);
        assert_eq!(value["space"]["disk_count"], 0);
        assert_eq!(value["space"]["fetched_at"], "");
        assert!(value["space"]["last_error"].is_null());
        assert!(value["space"]["disks"].as_array().unwrap().is_empty());
        assert_eq!(value["chunk_engine"]["polling_status"], "UNAVAILABLE");
        assert!(value["chunk_engine"]["last_error"].is_null());
        assert!(value["chunk_engine"]["disks"]
            .as_array()
            .unwrap()
            .is_empty());
        assert!(value["chunk_space_by_size"].as_array().unwrap().is_empty());
        assert_eq!(value["chunk_space_total"]["allocated_bytes"], 0);
        assert_eq!(value["chunk_space_total"]["reserved_bytes"], 0);
        assert_eq!(value["chunk_space_total"]["used_bytes"], 0);
        assert_eq!(value.as_object().unwrap().len(), 4);
    }

    #[test]
    fn storage_detail_block_builds_space_chunk_engine_and_totals() {
        let mut disk = space_disk("/data/0", 1000, 250);
        disk.qos_rule_index = Some(3);
        let space_info = HashMap::from([(
            7u32,
            StorageNodeSpaceInfo {
                disks: vec![disk],
                fetched_at: "2026-01-01 00:00:00".to_string(),
                last_error: Some("partial sample".to_string()),
            },
        )]);
        let ce_usage = HashMap::from([(
            7u32,
            ce_usage(
                vec![ce_disk(0, true, vec![by_size(1 << 20, 300, 100)])],
                "2026-01-02 00:00:00",
                None,
            ),
        )]);

        let value = storage_detail_json(&space_info, &ce_usage, 7);
        assert_eq!(value["space"]["fetched_at"], "2026-01-01 00:00:00");
        assert_eq!(value["space"]["last_error"], "partial sample");
        assert_eq!(value["space"]["disk_count"], 1);
        assert_eq!(value["space"]["total_used_bytes"], 750);
        assert_eq!(value["space"]["usage_pct"], 75.0);
        assert_eq!(value["space"]["disks"][0]["disk_index"], 0);
        assert_eq!(value["space"]["disks"][0]["path"], "/data/0");
        assert_eq!(value["space"]["disks"][0]["media_type"], "UNKNOWN");
        assert_eq!(value["space"]["disks"][0]["qos_rule_index"], 3);
        assert_eq!(value["space"]["disks"][0]["available_bytes"], 0);
        assert_eq!(value["chunk_engine"]["polling_status"], "CURRENT");
        assert_eq!(
            value["chunk_engine"]["disks"][0]["disk_error_status"],
            "IO_FAILED"
        );
        assert_eq!(value["chunk_engine"]["disks"][0]["capacity_bytes"], 1000);
        assert_eq!(value["chunk_space_by_size"][0]["used_bytes"], 200);
        assert_eq!(value["chunk_space_total"]["allocated_bytes"], 300);
        assert_eq!(value["chunk_space_total"]["used_bytes"], 200);
    }

    #[test]
    fn filters_select_nodes_by_status_polling_and_disk_error() {
        let node = NodeInfo {
            node_type: NodeType::Storage,
            status: hf3fs_client::NodeStatus::HeartbeatFailed,
            app: hf3fs_client::AppInfo {
                hostname: "Host-42".to_string(),
                ..Default::default()
            },
            ..Default::default()
        };
        let failed = ce_usage(
            vec![ce_disk(0, true, vec![]), ce_disk(1, false, vec![])],
            "t",
            None,
        );

        let matching = StorageFilters {
            hostname: Some("host".to_string()),
            status: Some("HEARTBEAT_FAILED"),
            polling_status: Some("CURRENT"),
            disk_error_status: Some("IO_FAILED"),
        };
        assert!(matching.matches(&node, Some(&failed)));

        let wrong_hostname = StorageFilters {
            hostname: Some("other".to_string()),
            status: None,
            polling_status: None,
            disk_error_status: None,
        };
        assert!(!wrong_hostname.matches(&node, Some(&failed)));

        let wrong_polling = StorageFilters {
            hostname: None,
            status: None,
            polling_status: Some("STALE"),
            disk_error_status: None,
        };
        assert!(!wrong_polling.matches(&node, Some(&failed)));

        // No chunk-engine sample: polling is UNAVAILABLE and no disk matches.
        let unavailable = StorageFilters {
            hostname: None,
            status: None,
            polling_status: Some("UNAVAILABLE"),
            disk_error_status: Some("NO_ERROR_REPORTED"),
        };
        assert!(!unavailable.matches(&node, None));
        let unavailable_only = StorageFilters {
            hostname: None,
            status: None,
            polling_status: Some("UNAVAILABLE"),
            disk_error_status: None,
        };
        assert!(unavailable_only.matches(&node, None));
    }

    #[test]
    fn parse_filters_rejects_unknown_enum_values_and_ignores_blank_ones() {
        let query = HashMap::from([
            ("hostname".to_string(), "  HOST  ".to_string()),
            ("status".to_string(), "".to_string()),
        ]);
        let filters = parse_filters(&query).expect("blank values are ignored");
        assert_eq!(filters.hostname.as_deref(), Some("host"));
        assert!(filters.status.is_none());

        for (key, value) in [
            ("status", "BOGUS"),
            ("polling_status", "FRESH"),
            ("disk_error_status", "FAILED"),
        ] {
            let query = HashMap::from([(key.to_string(), value.to_string())]);
            let error = parse_filters(&query)
                .err()
                .expect("unknown enum value must be a 400");
            assert_eq!(error.status, axum::http::StatusCode::BAD_REQUEST);
            assert!(
                error.message.contains("allowed values"),
                "{}",
                error.message
            );
        }
    }

    fn sample_meta() -> Meta {
        Meta {
            cluster: "cluster".to_string(),
            is_test: false,
            generated_at: "2026-01-01 00:00:00".to_string(),
            routing: None,
        }
    }

    #[test]
    fn list_response_serializes_with_snake_case_keys() {
        let response = StorageListResponse {
            meta: sample_meta(),
            total: 7,
            offset: 0,
            limit: 200,
            items: Vec::new(),
            summary: StorageListSummary {
                disk_errors: StorageDiskErrorCounts {
                    failed_disks: 1,
                    reported_disks: 2,
                    current_nodes: 3,
                    stale_nodes: 4,
                    unavailable_nodes: 5,
                },
                chunk_space_by_size: vec![ChunkSpaceBySizeRow {
                    chunk_size_bytes: 1 << 20,
                    allocated_bytes: 300,
                    reserved_bytes: 100,
                    used_bytes: 200,
                }],
            },
            disk_models: vec![DiskModelRow {
                manufacturer: "m".to_string(),
                media_type: "SSD".to_string(),
                firmware: "f".to_string(),
                disk_count: 2,
            }],
        };
        let value = serde_json::to_value(response).expect("response serializes");
        assert_eq!(
            value,
            serde_json::json!({
                "meta": {
                    "cluster": "cluster",
                    "is_test": false,
                    "generated_at": "2026-01-01 00:00:00",
                    "routing": null,
                },
                "total": 7,
                "offset": 0,
                "limit": 200,
                "items": [],
                "summary": {
                    "disk_errors": {
                        "failed_disks": 1,
                        "reported_disks": 2,
                        "current_nodes": 3,
                        "stale_nodes": 4,
                        "unavailable_nodes": 5,
                    },
                    "chunk_space_by_size": [{
                        "chunk_size_bytes": 1 << 20,
                        "allocated_bytes": 300,
                        "reserved_bytes": 100,
                        "used_bytes": 200,
                    }],
                },
                "disk_models": [{
                    "manufacturer": "m",
                    "media_type": "SSD",
                    "firmware": "f",
                    "disk_count": 2,
                }],
            })
        );
    }

    #[test]
    fn detail_response_serializes_with_snake_case_keys() {
        let block = storage_detail_block(
            &HashMap::new(),
            &HashMap::new(),
            &crate::chain_health::ChainHealth::default(),
            42,
        );
        let response = StorageDetailResponse {
            meta: sample_meta(),
            node: dto::node_dto(
                42,
                &storage_node(),
                &crate::chain_health::ChainHealth::default(),
            ),
            space: block.space,
            chunk_engine: block.chunk_engine,
            chunk_space_by_size: block.chunk_space_by_size,
            chunk_space_total: block.chunk_space_total,
        };
        let value = serde_json::to_value(response).expect("response serializes");
        let keys: Vec<&str> = value
            .as_object()
            .expect("object")
            .keys()
            .map(String::as_str)
            .collect();
        assert_eq!(
            keys,
            vec![
                "chunk_engine",
                "chunk_space_by_size",
                "chunk_space_total",
                "meta",
                "node",
                "space",
            ],
            "stable JSON key order is the serde_json BTreeMap order"
        );
        assert_eq!(value["space"]["disk_count"], 0);
        assert_eq!(value["space"]["fetched_at"], "");
        assert_eq!(value["chunk_engine"]["polling_status"], "UNAVAILABLE");
        assert_eq!(value["chunk_space_total"]["allocated_bytes"], 0);
        assert_eq!(value["node"]["node_id"], 42);
    }

    #[test]
    fn openapi_document_registers_every_path_and_typed_bodies() {
        let (_, document) = routes().split_for_parts();
        let json = serde_json::to_value(&document).expect("document serializes");
        let schemas = &json["components"]["schemas"];
        for name in [
            "StorageListResponse",
            "StorageDetailResponse",
            "StorageNodeRow",
            "StorageListSummary",
            "StorageDiskErrorCounts",
            "StorageSpace",
            "StorageChunkEngine",
            "ChunkEngineDiskListResponse",
            "StorageChunkEngineDiskRow",
        ] {
            assert!(schemas[name].is_object(), "missing schema {name}");
        }

        // JSON keys (and therefore schema properties) are snake_case.
        let row_properties = &schemas["StorageNodeRow"]["properties"];
        for name in [
            "node_id",
            "node_type",
            "critical",
            "local_status",
            "critical_disks",
            "last_heartbeat",
            "config_version",
            "release_version",
            "disk_count",
            "failed_disks",
            "polling_status",
            "total_capacity_bytes",
            "total_free_bytes",
            "total_used_bytes",
            "usage_pct",
        ] {
            assert!(row_properties[name].is_object(), "schema property {name}");
        }
        // The unbounded cluster-wide disk table is no longer embedded in the list.
        assert!(schemas["StorageListResponse"]["properties"]
            .get("chunk_engine_disks")
            .is_none());
        assert!(schemas["StorageChunkEngineDiskRow"]["properties"]["node_id"].is_object());
        assert!(schemas["StorageChunkEngineDiskRow"]["properties"]["usage_by_size"].is_object());
        assert!(schemas["SpaceDiskRow"]["properties"]["media_type"].is_object());
        assert!(schemas["SpaceDiskRow"]["properties"]["qos_rule_index"].is_object());
        assert!(schemas["DiskModelRow"]["properties"]["media_type"].is_object());
        for schema in [
            "StorageChunkEngineDiskRow",
            "ChunkEngineDiskRow",
            "SpaceDiskRow",
        ] {
            assert!(
                schemas[schema]["properties"]["critical"].is_object(),
                "missing {schema}.critical"
            );
        }
        assert!(schemas["StorageListSummary"]["properties"]["disk_errors"].is_object());
        assert!(schemas["ChunkSpaceBySizeRow"]["properties"]["chunk_size_bytes"].is_object());

        let list_path = "/api/v1/clusters/{cluster}/storages";
        let list = &json["paths"][list_path]["get"];
        assert_eq!(list["tags"][0], "Storages");
        assert_eq!(
            list["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/StorageListResponse"
        );
        let query_params: Vec<&str> = list["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        for name in [
            "cluster",
            "hostname",
            "status",
            "polling_status",
            "disk_error_status",
            "offset",
            "limit",
        ] {
            assert!(query_params.contains(&name), "missing parameter {name}");
        }

        let disks_path = "/api/v1/clusters/{cluster}/chunk-engine/disks";
        let disks = &json["paths"][disks_path]["get"];
        assert_eq!(disks["tags"][0], "Storages");
        assert_eq!(
            disks["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/ChunkEngineDiskListResponse"
        );
        assert_eq!(
            disks["responses"]["400"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/ErrorBody"
        );
        let disk_params: Vec<&str> = disks["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        for name in [
            "cluster",
            "node_id",
            "disk_error_status",
            "polling_status",
            "offset",
            "limit",
        ] {
            assert!(disk_params.contains(&name), "missing parameter {name}");
        }

        let detail_path = "/api/v1/clusters/{cluster}/storages/{node_id}";
        let detail = &json["paths"][detail_path]["get"];
        assert_eq!(detail["tags"][0], "Storages");
        assert_eq!(
            detail["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/StorageDetailResponse"
        );
        let path_params: Vec<&str> = detail["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert_eq!(path_params, vec!["cluster", "node_id"]);
    }

    #[test]
    fn storage_nodes_are_sorted_by_numeric_id_and_skip_non_storage_nodes() {
        let mut info = RoutingInfo::default();
        info.nodes.insert("9".to_string(), storage_node());
        info.nodes.insert("2".to_string(), storage_node());
        info.nodes.insert(
            "3".to_string(),
            NodeInfo {
                node_type: NodeType::Meta,
                ..Default::default()
            },
        );

        let nodes = storage_nodes(&info);
        assert_eq!(nodes.len(), 2);
        assert_eq!(nodes[0].0, 2);
        assert_eq!(nodes[1].0, 9);
    }
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

/// `/api/v1` routes of this module, collected into the OpenAPI document by
/// `utoipa-axum`.
///
/// One `.routes(routes!(handler))` call per path: utoipa-axum merges the
/// handlers of a single `routes!` invocation into one method router, which
/// would panic at startup with overlapping method routes.
pub fn routes() -> utoipa_axum::router::OpenApiRouter<std::sync::Arc<crate::context::WrappedState>>
{
    use utoipa_axum::routes;
    utoipa_axum::router::OpenApiRouter::new()
        .routes(routes!(list))
        .routes(routes!(detail))
        .routes(routes!(chunk_engine_disks))
}
