//! GC API: GC status overview, GC worker detail, GC disk detail and GC chain
//! detail.
//!
//! # Data sources
//!
//! Every endpoint here is a pure read of the in-process per-cluster cache
//! (`CachedClusterData::gc_disk_status` and `CachedClusterData::gc_chain_index`);
//! no RPC is issued on the request path. The cache is refreshed by the
//! background poller every `refresh_interval_secs` (default 3s), so responses
//! age with the snapshot: `meta.routing` carries routing-info freshness and
//! each GC worker row / disk status carries `fetched_at`/`last_error` for the GC
//! poll freshness.
//!
//! * `gc_disk_status[gc_node_id]` is the raw `GcWorkerSerde.getDiskStatus`
//!   payload of one GC worker. A failed poll replaces the previous snapshots of
//!   that worker with an empty disk list and sets `last_error`.
//! * `gc_chain_index[chain_id]` is a cluster-wide index rebuilt from all worker
//!   snapshots after each poll pass, keeping the entry with the largest
//!   `total_size`. Only `is_local_head` entries carry real scan data; non-head
//!   entries are skeletons (`total_size` 0, empty `table_stats`).
//!
//! # Aggregation semantics (mirroring the HTML pages)
//!
//! Cluster-wide aggregations (`summary`, `table_summary`, `hotspot_roots`,
//! `active_chains`, `chain_errors`) only consider chains with `is_local_head`;
//! non-head copies are skeletons. Distributions merged across chains are
//! **approximate**: [`agg_dist`] takes the arithmetic mean of every percentile
//! and the max of the maxima, because a true TDigest merge is not possible from
//! the already-reduced per-chain summaries. Zero-access blob ratios are exact
//! per-chain counts, so cross-chain values use weighted means instead: table
//! ratios are weighted by `access_count_samples`, aggregated hotspot ratios by
//! the hotspots' blob counts (see `weighted_zero_ratio`). Hotspot lists are
//! capped at the 50 largest entries, exactly like the pages.
//!
//! # Timestamps
//!
//! Producer timestamps are timezone-less local-time strings. A never-set
//! `UtcTime` arrives as the producer's local rendering of the Unix epoch
//! (`1970-01-01 ...`, or `1969-12-31 ...` west of UTC) and some fields use an
//! empty string. Both are emitted as JSON `null` and never as a real timestamp
//! ([`is_unset_time`]); they are also ignored when picking "oldest"/"max"
//! extremes as long as a real timestamp exists.
//!
//! # Determinism
//!
//! `gc_disk_status` is a `HashMap`, so every aggregation first walks it through
//! [`sorted_gc_entries`] and [`sorted_disks`] (ascending GC node id, then
//! ascending `(storage_node_id, disk_index)`); this makes ties, "first match" and
//! "first non-empty user" rules deterministic. Table keyed maps are
//! `BTreeMap`s (table name ascending). The sort key of every list is documented
//! on its handler; no response depends on hash-map iteration order.

use std::collections::{BTreeMap, HashMap};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{
    Distribution, GcChainSummary, GcDiskStatus, GcTableStats, NodeInfo, NodeType, RoutingInfo,
};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::state::GcNodeDiskStatus;

use super::dto;
use super::schemas::{ErrorBody, Meta};
use super::{
    cluster_scope, meta as meta_of, path_id, routing_info as routing_info_of, ApiError, ApiResult,
};

/// Maximum number of aggregated hotspot root rows (same cap as the pages).
const HOTSPOT_LIMIT: usize = 50;
/// Number of top chains shown per disk row (same as the GC worker detail page).
const DISK_TOP_CHAINS: usize = 5;
/// Chain states that are always present in a `chain_states` object (the four
/// counters the GC pages always render); any other observed state is added as
/// its own key.
const BASE_CHAIN_STATES: [&str; 4] = ["IDLE", "LISTING", "MERGING", "EVICTING"];

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// Approximate distribution statistics of a GC measurement.
///
/// Distributions merged across chains are the arithmetic mean of the per-chain
/// percentiles and the max of the maxima: a true TDigest merge is not possible
/// from the already-reduced per-chain summaries.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct DistributionDto {
    pub min: f32,
    pub p25: f32,
    pub p50: f32,
    pub p75: f32,
    pub p90: f32,
    pub p99: f32,
    pub max: f32,
}

impl DistributionDto {
    fn from_dist(dist: &Distribution) -> Self {
        Self {
            min: dist.min,
            p25: dist.p25,
            p50: dist.p50,
            p75: dist.p75,
            p90: dist.p90,
            p99: dist.p99,
            max: dist.max,
        }
    }
}

/// Durations of the last GC phases of a chain, in milliseconds.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcDurations {
    /// Phase 1 (list) duration.
    pub list_ms: i64,
    /// Phase 2 (merge) duration.
    pub merge_ms: i64,
    /// Phase 3 (evict) duration.
    pub gc_ms: i64,
}

/// GC worker counts of a cluster.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcWorkerCounts {
    /// Number of GC worker nodes in routing info.
    pub total: usize,
    /// GC workers without a usable cached disk snapshot (never polled, last
    /// poll failed, or reported no disks).
    pub failed: usize,
}

/// GC worker + disk address: which GC worker reported which disk.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcDiskNodeRef {
    pub gc_node_id: u32,
    pub storage_node_id: u32,
    pub disk_index: u32,
}

/// The chain using the most of its capacity limit (the "GC Summary" card).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainUsageRef {
    pub gc_node_id: u32,
    pub storage_node_id: u32,
    pub disk_index: u32,
    pub chain_id: u32,
    /// `total_size / capacity_limit * 100` (0 when the limit is 0).
    pub usage_pct: f64,
    pub total_size_bytes: u64,
}

/// The chain with the oldest non-unset scan start time.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainScanRef {
    pub gc_node_id: u32,
    pub storage_node_id: u32,
    pub disk_index: u32,
    pub chain_id: u32,
    pub scan_start_time: String,
}

/// The chain with the largest evicted size.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainEvictionRef {
    pub gc_node_id: u32,
    pub storage_node_id: u32,
    pub disk_index: u32,
    pub chain_id: u32,
    pub evicted_size_bytes: u64,
}

/// The "GC Summary" card: totals over every local-head chain of every worker.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcSummary {
    /// Number of local-head chains (non-head copies are skeletons and skipped).
    pub total_chains: u64,
    /// Count per local-head chain state (`IDLE`, `LISTING`, `MERGING`,
    /// `EVICTING`, plus any other observed state). Always contains the four
    /// base states.
    pub chain_states: BTreeMap<String, u32>,
    /// Chain with the highest usage percentage; `null` when there is no
    /// local-head chain.
    pub max_usage: Option<GcChainUsageRef>,
    /// Chain with the oldest real scan start time; `null` when unset.
    pub oldest_scan: Option<GcChainScanRef>,
    /// Chain with the largest evicted size; `null` when nothing was evicted.
    pub max_eviction: Option<GcChainEvictionRef>,
}

/// One "Table Summary" row: aggregated over all local-head chains.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcTableSummaryRow {
    pub table: String,
    /// Retained blob count; not the weight of `zero_access_count_ratio`.
    pub total_blobs: u64,
    pub total_size_bytes: u64,
    /// Newest `oldest_access_time` observed for the table; `null` when unset.
    pub oldest_access_time: Option<String>,
    /// Newest `newest_access_time` observed for the table; `null` when unset.
    pub newest_access_time: Option<String>,
    /// Age of `oldest_access_time` in days; `null` when unset/unparsable.
    pub max_blob_age_days: Option<f64>,
    /// Chain that provided the newest `oldest_access_time`; `null` when unset.
    pub oldest_access_chain_id: Option<u32>,
    /// Approximate merged reuse-age distribution (seconds).
    pub reuse_age: DistributionDto,
    /// Approximate merged reuse-age distribution of accessed STATE blobs.
    pub state_reuse_age: DistributionDto,
    /// Approximate merged access-count distribution over every scanned blob of
    /// the table (accesses per blob, unit: access count, not seconds). Unlike
    /// `reuse_age`, all-zero distributions are valid observations and are
    /// included: a table whose scanned blobs were never accessed has an
    /// all-zero distribution, not a missing one.
    pub access_count: DistributionDto,
    /// Weighted mean of the chains' zero-access blob ratios, in `[0, 1]`
    /// (weight: `access_count_samples`); `0` when there are no samples.
    pub zero_access_count_ratio: f32,
}

/// Per-chain contribution to a aggregated hotspot root.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcHotspotChainRef {
    pub chain_id: u32,
    pub total_size_bytes: u64,
}

/// One "Hotspot Roots" row: hotspots of all local-head chains merged by
/// `(table, root)`, ranked by aggregated size, top 50.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcHotspotRootRow {
    /// 1-based rank.
    pub rank: usize,
    pub table: String,
    pub root: String,
    /// First non-empty user in deterministic traversal order.
    pub user: String,
    pub blob_count: u64,
    pub total_size_bytes: u64,
    pub age_distribution: DistributionDto,
    pub access_count_distribution: DistributionDto,
    /// Weighted mean of the per-chain zero-access blob ratios of this hotspot,
    /// in `[0, 1]` (weight: the hotspot's `blob_count`, which is its scan-time
    /// count); `0` when the aggregated hotspot has no blobs.
    pub zero_access_count_ratio: f32,
    /// Per-chain contributions, largest first.
    pub chains: Vec<GcHotspotChainRef>,
}

/// One active (non-idle) local-head chain row.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcActiveChainRow {
    pub chain_id: u32,
    /// Normalized state (`""` from the producer is reported as `IDLE`).
    pub state: String,
    pub gc_node_id: u32,
    pub storage_node_id: u32,
    pub disk_index: u32,
    pub capacity_limit_bytes: u64,
    pub total_size_bytes: u64,
    pub usage_pct: f64,
    pub total_blobs: u64,
    pub scan_start_time: Option<String>,
    pub durations: GcDurations,
    pub evicted_blobs: u64,
    pub evicted_size_bytes: u64,
    pub skipped_blobs: u64,
    pub last_gc_time: Option<String>,
    /// Raw error text (empty when there is none); errors also appear in
    /// `chain_errors`.
    pub last_error: String,
    pub last_error_time: Option<String>,
}

/// One chain with a non-empty `last_error`.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainErrorRow {
    pub chain_id: u32,
    pub gc_node_id: u32,
    pub storage_node_id: u32,
    pub disk_index: u32,
    pub error_time: Option<String>,
    pub error: String,
}

/// One GC worker row of the GC status page.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcWorkerRow {
    pub node_id: u32,
    pub hostname: String,
    #[schema(value_type = String)]
    pub status: &'static str,
    pub config_version: u64,
    #[schema(value_type = String)]
    pub config_status: &'static str,
    pub disk_count: usize,
    pub total_chains: u64,
    /// Count per local-head chain state; always contains the four base states.
    pub chain_states: BTreeMap<String, u32>,
    pub capacity_bytes: u64,
    pub free_bytes: u64,
    pub used_bytes: u64,
    pub usage_pct: f64,
    /// Local time of the last successful disk-status poll; `null` when never
    /// polled.
    pub fetched_at: Option<String>,
    /// Error of the last failed poll, cleared on success.
    pub last_error: Option<String>,
}

/// `GET /api/v1/clusters/{cluster}/gc` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcListResponse {
    pub meta: Meta,
    pub workers: GcWorkerCounts,
    pub summary: GcSummary,
    pub table_summary: Vec<GcTableSummaryRow>,
    pub hotspot_roots: Vec<GcHotspotRootRow>,
    pub active_chains: Vec<GcActiveChainRow>,
    pub chain_errors: Vec<GcChainErrorRow>,
    pub gc_workers: Vec<GcWorkerRow>,
}

/// Aggregate "Disk Status" card of one GC worker.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcDiskStatusCard {
    pub fetched_at: Option<String>,
    pub last_error: Option<String>,
    pub disk_count: usize,
    pub total_chains: u64,
    pub local_head_chains: u64,
    pub capacity_bytes: u64,
    pub free_bytes: u64,
    pub used_bytes: u64,
    pub usage_pct: f64,
    pub chain_states: BTreeMap<String, u32>,
}

/// One top-chain entry of a disk row.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcTopChainRow {
    pub chain_id: u32,
    pub usage_pct: f64,
}

/// One row of the GC worker "Disks" table.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcDiskRow {
    // Raw `GcDiskStatus` scalar fields.
    pub node_id: u32,
    pub disk_index: u32,
    pub disk_path: String,
    pub disk_capacity: u64,
    pub disk_free: u64,
    pub total_chains: u32,
    pub local_head_chains: u32,
    pub ec_target_used_size: u64,
    pub last_update_time: Option<String>,
    // Derived aggregates computed like the page.
    pub path: String,
    /// Sum of the chains' per-chain capacity limits.
    pub capacity_limit_bytes: u64,
    pub free_bytes: u64,
    pub used_bytes: u64,
    pub usage_pct: f64,
    pub chain_states: BTreeMap<String, u32>,
    /// Number of chains reported for the disk.
    pub chain_count: usize,
    /// Local-head chains that are not idle.
    pub active_chains: usize,
    /// Top chains by usage percentage (ties by chain id), at most
    /// [`DISK_TOP_CHAINS`] entries.
    pub top_chains: Vec<GcTopChainRow>,
}

/// `GET /api/v1/clusters/{cluster}/gc/{gc_node_id}` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcNodeDetailResponse {
    pub meta: Meta,
    pub node: dto::NodeDto,
    /// Aggregate disk-status card; `null` when the worker was never polled
    /// successfully or its last poll failed.
    pub disk_status: Option<GcDiskStatusCard>,
    pub disks: Vec<GcDiskRow>,
    pub active_chains: Vec<GcActiveChainRow>,
    pub chain_errors: Vec<GcChainErrorRow>,
}

/// Normalized per-table breakdown row of a chain.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcTableStatsRow {
    pub table: String,
    pub blob_count: u64,
    pub total_size_bytes: u64,
    /// Relative to the owning chain's capacity limit.
    pub usage_pct: f64,
    pub oldest_access_time: Option<String>,
    pub newest_access_time: Option<String>,
    pub reuse_age: DistributionDto,
    pub state_reuse_age: DistributionDto,
    /// Distribution of the merged access count over every scanned blob of the
    /// table (unit: access count, not seconds); includes zero-access blobs, so
    /// an all-zero distribution is a valid observation.
    pub access_count: DistributionDto,
    /// Fraction in `[0, 1]` of the table's scanned blobs with a zero merged
    /// access count, as reported for this chain.
    pub zero_access_count_ratio: f32,
    /// Blob count keyed by blob size in bytes as a decimal string.
    pub blob_count_by_size: BTreeMap<String, u64>,
}

/// One chain row of the GC disk detail page: the role as reported for this disk
/// plus the resolved scan data.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcResolvedChainRow {
    pub chain_id: u32,
    /// Whether the chain is a local head on this disk (real scan data).
    pub is_local_head: bool,
    /// `index` when the scan data was taken from the cluster-wide GC chain
    /// index, `disk` when it came from this worker's snapshot.
    #[schema(value_type = String)]
    pub resolved_from: &'static str,
    pub state: String,
    pub capacity_limit_bytes: u64,
    pub total_size_bytes: u64,
    pub usage_pct: f64,
    pub total_blobs: u64,
    pub scan_start_time: Option<String>,
    pub table_stats: Vec<GcTableStatsRow>,
    pub durations: GcDurations,
    pub last_gc_time: Option<String>,
    pub evicted_blobs: u64,
    pub evicted_size_bytes: u64,
    pub skipped_blobs: u64,
    pub last_error: String,
    pub last_error_time: Option<String>,
}

/// `GET /api/v1/clusters/{cluster}/gc/{gc_node_id}/disks/{storage_node_id}/{disk_index}`
/// response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcDiskDetailResponse {
    pub meta: Meta,
    /// Identifies the GC worker and the disk addressed by the request.
    pub node: GcDiskNodeRef,
    pub disk: GcDiskRow,
    /// Chains located on the disk, local heads first.
    pub chains: Vec<GcResolvedChainRow>,
    /// Sorted table names for the legend.
    pub table_names: Vec<String>,
}

/// The resolved chain summary displayed on the GC chain detail page.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainSummaryModel {
    pub chain_id: u32,
    pub is_local_head: bool,
    pub state: String,
    pub scan_start_time: Option<String>,
    pub total_blobs: u64,
    /// Raw `GcChainSummary.total_size` field name, kept for compatibility.
    pub total_size: u64,
    /// The same value as `total_size`, under the page's derived name.
    pub total_size_bytes: u64,
    pub capacity_limit: u64,
    pub last_list_duration_ms: i64,
    pub last_merge_duration_ms: i64,
    pub last_gc_start_time: Option<String>,
    pub last_gc_duration_ms: i64,
    pub evicted_blobs: u64,
    pub evicted_size: u64,
    pub skipped_blobs: u64,
    pub last_gc_time: Option<String>,
    pub last_error: String,
    pub last_error_time: Option<String>,
    pub delete_boost_active: bool,
    pub delete_boost_batch_size: u32,
    pub delete_boost_concurrency: u32,
    pub delete_boost_evict_size_limit: u64,
    pub delete_boost_max_batch_ratio: f64,
    pub usage_pct: f64,
    pub table_stats: Vec<GcTableStatsRow>,
}

/// One hotspot row of the GC chain detail page.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainHotspotRow {
    pub table: String,
    pub root: String,
    pub user: String,
    pub blob_count: u64,
    pub total_size_bytes: u64,
    /// Relative to the total size of the table that contains the hotspot.
    pub pct_of_table: f64,
    pub age_distribution: DistributionDto,
    pub access_count_distribution: DistributionDto,
    /// Fraction in `[0, 1]` of the hotspot's blobs with a zero merged access
    /// count, as reported for this chain.
    pub zero_access_count_ratio: f32,
}

/// `GET /api/v1/clusters/{cluster}/gc-chains/{chain_id}` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct GcChainDetailResponse {
    pub meta: Meta,
    pub chain_id: u32,
    /// `index` when the displayed summary is the cluster-wide index entry,
    /// `disk` when it was read from a worker snapshot.
    #[schema(value_type = String)]
    pub resolved_from: &'static str,
    pub chain: GcChainSummaryModel,
    /// Location of the chain's head target; `null` when unknown.
    pub head_location: Option<GcDiskNodeRef>,
    /// Per-table breakdown, largest first.
    pub tables: Vec<GcTableStatsRow>,
    /// Top-50 hotspots, largest first.
    pub hotspots: Vec<GcChainHotspotRow>,
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/gc` — the GC status page as JSON.
///
/// Query parameters are accepted and ignored: the page has no server-side
/// filters. Requires cached routing info (else `503`).
///
/// Ordering (deterministic):
/// * `gc_workers` — ascending node id.
/// * `active_chains`, `chain_errors` — ascending chain id (ties by
///   `(gc_node_id, storage_node_id, disk_index)`).
/// * `table_summary` — ascending table name.
/// * `hotspot_roots` — aggregated `total_size_bytes` descending, then table name,
///   then root; top 50.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/gc",
    tag = "GC",
    summary = "GC status overview",
    description = "GC worker summary, aggregate GC summary, table summary, top-50 hotspot roots, active chains and chain errors. Served entirely from the WebUI's cached per-cluster GC disk-status snapshots (refreshed by the background poller every refresh_interval_secs, default 3s); no RPC is issued on the request path, so the data ages with the snapshot (see meta.routing for routing-info freshness). Cluster-wide aggregations only consider local-head chains; distributions merged across chains are the arithmetic mean of the per-chain percentiles and the max of the maxima (approximate, a true TDigest merge is impossible from reduced summaries). Zero-access blob ratios use weighted means (table-level by access_count_samples, aggregated hotspots by their scan-time blob counts). Ordering: gc_workers by node id, active_chains/chain_errors by chain id, table_summary by table name, hotspot_roots by aggregated size descending (top 50).",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
    ),
    responses(
        (status = 200, description = "GC status overview document.", body = GcListResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn list(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info_of(entry)?;
        let empty_status = HashMap::new();
        let status = entry
            .map(|cached| &cached.gc_disk_status)
            .unwrap_or(&empty_status);

        let (worker_total, worker_failed, gc_workers) = gc_worker_rows(info, status);

        Ok(GcListResponse {
            meta,
            workers: GcWorkerCounts {
                total: worker_total,
                failed: worker_failed,
            },
            summary: gc_summary(status),
            table_summary: table_summary(status),
            hotspot_roots: hotspot_roots(status),
            active_chains: active_chain_rows(status, None),
            chain_errors: chain_error_rows(status, None),
            gc_workers,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/gc/{gc_node_id}` — one GC worker: the shared
/// node DTO, its aggregate disk status, one row per disk, its active chains and
/// its chain errors.
///
/// `400` when `gc_node_id` is not numeric, `404` when the node is absent from
/// routing info or is not a GC worker, `503` when routing info is unavailable.
/// A GC worker that exists but has never been polled successfully (or whose
/// last poll failed) has `disk_status: null` and empty arrays — not an error.
///
/// Ordering: `disks` by `(node_id, disk_index)`; `active_chains` and
/// `chain_errors` by chain id.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/gc/{gc_node_id}",
    tag = "GC",
    summary = "One GC worker and its disks",
    description = "The shared node DTO, the worker's aggregate disk-status card, one row per GC-managed disk, its active chains and its chain errors. Served from the cached routing info and cached GC disk-status snapshots (no RPC on the request path). A GC worker that exists but has never been polled successfully (or whose last poll failed) has disk_status null and empty arrays — that is not an error. Ordering: disks by (node_id, disk_index); active_chains and chain_errors by chain id.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("gc_node_id" = u32, Path, description = "Numeric node id of the GC worker (routing-info node id)."),
    ),
    responses(
        (status = 200, description = "GC worker detail document.", body = GcNodeDetailResponse),
        (status = 400, description = "gc_node_id is not a number.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster, or the node is absent from routing info or is not a GC worker.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn node_detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, gc_node_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let gc_node_id: u32 = path_id(&gc_node_id, "GC worker node id")?;
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info_of(entry)?;
        let node = info.nodes.get(&gc_node_id.to_string()).ok_or_else(|| {
            ApiError::not_found(format!("node {gc_node_id} not found in routing info"))
        })?;
        if node.node_type != NodeType::GcWorker {
            return Err(ApiError::not_found(format!(
                "node {gc_node_id} is a {} node, not a GC worker",
                components::node_type_str(&node.node_type)
            )));
        }

        let empty_status = HashMap::new();
        let status = entry
            .map(|cached| &cached.gc_disk_status)
            .unwrap_or(&empty_status);
        let gcs = status.get(&gc_node_id);

        let disk_status = gcs.map(disk_status_card);
        let disks: Vec<GcDiskRow> = gcs
            .map(sorted_disks)
            .unwrap_or_default()
            .into_iter()
            .map(gc_disk_row)
            .collect();

        Ok(GcNodeDetailResponse {
            meta,
            node: dto::node_dto(
                gc_node_id,
                node,
                &crate::chain_health::ChainHealth::default(),
            ),
            disk_status,
            disks,
            active_chains: active_chain_rows(status, Some(gc_node_id)),
            chain_errors: chain_error_rows(status, Some(gc_node_id)),
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/gc/{gc_node_id}/disks/{storage_node_id}/{disk_index}`
/// — one GC-managed disk with every CR chain located on it.
///
/// `400` for non-numeric path ids; `404` when the GC worker has no cached
/// snapshot or the disk is not part of it. Routing info is not required (the
/// page renders from the GC cache only), so this never answers `503`.
///
/// Non-head chain rows are resolved through `gc_chain_index` (`resolved_from`
/// `"index"`); when the index has no entry yet they fall back to the skeleton
/// reported for the disk (`resolved_from` `"disk"`). Head rows always use the
/// disk entry (`"disk"`). Ordering: local-head chains first, then resolved
/// total size descending, then chain id.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/gc/{gc_node_id}/disks/{storage_node_id}/{disk_index}",
    tag = "GC",
    summary = "One GC-managed disk and its chains",
    description = "The disk row from the GC worker's cached disk-status snapshot plus every CR chain located on it. Routing info is not required (the page renders from the cached GC data only), so this operation never answers 503. Non-head chain rows are resolved through the cluster-wide GC chain index (resolved_from \"index\"); when the index has no entry they fall back to the skeleton reported for the disk (resolved_from \"disk\"). Head rows always use the disk entry. Ordering: local-head chains first, then resolved total size descending, then chain id.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("gc_node_id" = u32, Path, description = "Numeric node id of the GC worker."),
        ("storage_node_id" = u32, Path, description = "Storage node id the GC disk belongs to."),
        ("disk_index" = u32, Path, description = "Disk index on the storage node."),
    ),
    responses(
        (status = 200, description = "GC disk detail document.", body = GcDiskDetailResponse),
        (status = 400, description = "A path id is not a number.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster, no cached snapshot for the GC worker, or the disk is not part of it.", body = ErrorBody),
    )
)]
pub async fn disk_detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, gc_node_id, storage_node_id, disk_index)): Path<(
        String,
        String,
        String,
        String,
    )>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let gc_node_id: u32 = path_id(&gc_node_id, "GC worker node id")?;
    let storage_node_id: u32 = path_id(&storage_node_id, "storage node id")?;
    let disk_index: u32 = path_id(&disk_index, "disk index")?;

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let empty_status = HashMap::new();
        let empty_index = HashMap::new();
        let status = entry
            .map(|cached| &cached.gc_disk_status)
            .unwrap_or(&empty_status);
        let chain_index = entry
            .map(|cached| &cached.gc_chain_index)
            .unwrap_or(&empty_index);

        let gcs = status.get(&gc_node_id).ok_or_else(|| {
            ApiError::not_found(format!(
                "no GC disk status snapshot for GC worker {gc_node_id}"
            ))
        })?;
        let disk = gcs
            .disks
            .iter()
            .find(|disk| disk.node_id == storage_node_id && disk.disk_index == disk_index)
            .ok_or_else(|| {
                ApiError::not_found(format!(
                    "disk (storage node {storage_node_id}, index {disk_index}) \
                     not found on GC worker {gc_node_id}"
                ))
            })?;

        // Resolve every chain to the entry that carries the real scan data.
        let mut rows: Vec<(&GcChainSummary, &GcChainSummary, &'static str)> = disk
            .chains
            .iter()
            .map(|chain| {
                let (resolved, from) = resolve_disk_chain(chain, chain_index);
                (chain, resolved, from)
            })
            .collect();
        rows.sort_by(|a, b| {
            b.0.is_local_head
                .cmp(&a.0.is_local_head)
                .then_with(|| b.1.total_size.cmp(&a.1.total_size))
                .then_with(|| a.0.chain_id.cmp(&b.0.chain_id))
        });

        // Table names for the legend: head chains plus the resolved index
        // entries of non-head chains (same set the page colours).
        let mut table_names: Vec<String> = rows
            .iter()
            .flat_map(|(_, resolved, _)| resolved.table_stats.iter().map(|ts| ts.table.clone()))
            .collect();
        table_names.sort_unstable();
        table_names.dedup();

        let chains: Vec<GcResolvedChainRow> = rows
            .into_iter()
            .map(|(chain, resolved, from)| resolved_chain_row(chain, resolved, from))
            .collect();

        Ok(GcDiskDetailResponse {
            meta,
            node: GcDiskNodeRef {
                gc_node_id,
                storage_node_id,
                disk_index,
            },
            disk: gc_disk_row(disk),
            chains,
            table_names,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/gc-chains/{chain_id}` — one GC chain: the
/// resolved chain summary, the location of its head target, the per-table
/// breakdown and the aggregated top-50 hotspots.
///
/// Resolution mirrors the GC chain detail page: prefer a local-head
/// `gc_chain_index` entry, else look for a local-head entry on some disk, else
/// fall back to the index entry, else to any disk entry. `resolved_from` says
/// where the displayed data came from (`"index"`/`"disk"`). `404` when the
/// chain is not present in the cached GC data at all. Routing info is not
/// required.
///
/// Ordering: `tables` by `total_size_bytes` descending then table name;
/// `hotspots` by `total_size_bytes` descending (then table, then root), top 50.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/gc-chains/{chain_id}",
    tag = "GC",
    summary = "One GC chain scan summary and hotspots",
    description = "The resolved chain summary, the location of its head target, the per-table breakdown and the aggregated top-50 hotspots. Resolution mirrors the GC chain detail page: prefer a local-head gc_chain_index entry, else a local-head entry on some disk, else the index entry, else any disk entry; resolved_from says whether the displayed data came from the cluster-wide index (\"index\") or a worker snapshot (\"disk\"). Served from the cached GC data only (no RPC); routing info is not required. Ordering: tables by size descending then table name; hotspots by size descending (then table, then root), top 50.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_id" = u32, Path, description = "Numeric chain id."),
    ),
    responses(
        (status = 200, description = "GC chain detail document.", body = GcChainDetailResponse),
        (status = 400, description = "chain_id is not a number.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster, or the chain is absent from every cached GC snapshot.", body = ErrorBody),
    )
)]
pub async fn chain_detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, chain_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let chain_id: u32 = path_id(&chain_id, "chain id")?;
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let empty_status = HashMap::new();
        let empty_index = HashMap::new();
        let status = entry
            .map(|cached| &cached.gc_disk_status)
            .unwrap_or(&empty_status);
        let chain_index = entry
            .map(|cached| &cached.gc_chain_index)
            .unwrap_or(&empty_index);

        let (chain, resolved_from, head_location) = resolve_chain(status, chain_index, chain_id)
            .ok_or_else(|| {
                ApiError::not_found(format!(
                    "chain {chain_id} not found in any cached GC disk status snapshot"
                ))
            })?;

        let tables = table_stats_rows(&chain.table_stats, chain.capacity_limit);
        let chain_model = chain_summary_model(chain, &tables);

        Ok(GcChainDetailResponse {
            meta,
            chain_id,
            resolved_from,
            chain: chain_model,
            head_location: head_location.map(|loc| GcDiskNodeRef {
                gc_node_id: loc.gc_node_id,
                storage_node_id: loc.storage_node_id,
                disk_index: loc.disk_index,
            }),
            tables,
            hotspots: chain_hotspot_rows(chain),
        })
    })
    .await
}

// ---------------------------------------------------------------------------
// Deterministic iteration helpers
// ---------------------------------------------------------------------------

/// Identity of one chain occurrence: which GC worker reported which disk.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
struct ChainLoc {
    gc_node_id: u32,
    storage_node_id: u32,
    disk_index: u32,
    chain_id: u32,
}

impl ChainLoc {
    fn new(gc_node_id: u32, disk: &GcDiskStatus, chain_id: u32) -> Self {
        Self {
            gc_node_id,
            storage_node_id: disk.node_id,
            disk_index: disk.disk_index,
            chain_id,
        }
    }
}

/// All cached GC worker entries, sorted by GC node id.
fn sorted_gc_entries(status: &HashMap<u32, GcNodeDiskStatus>) -> Vec<(u32, &GcNodeDiskStatus)> {
    let mut entries: Vec<(u32, &GcNodeDiskStatus)> = status
        .iter()
        .map(|(&node_id, gcs)| (node_id, gcs))
        .collect();
    entries.sort_by_key(|(node_id, _)| *node_id);
    entries
}

/// Disks of one GC worker in a stable order.
fn sorted_disks(gcs: &GcNodeDiskStatus) -> Vec<&GcDiskStatus> {
    let mut disks: Vec<&GcDiskStatus> = gcs.disks.iter().collect();
    disks.sort_by_key(|disk| (disk.node_id, disk.disk_index));
    disks
}

/// A local-head chain together with where it was reported.
struct HeadChain<'a> {
    loc: ChainLoc,
    chain: &'a GcChainSummary,
}

/// Every local-head chain of every cached GC worker, sorted by [`ChainLoc`].
fn head_chains(status: &HashMap<u32, GcNodeDiskStatus>) -> Vec<HeadChain<'_>> {
    let mut heads: Vec<HeadChain<'_>> = Vec::new();
    for (gc_node_id, gcs) in sorted_gc_entries(status) {
        for disk in &gcs.disks {
            for chain in &disk.chains {
                if chain.is_local_head {
                    heads.push(HeadChain {
                        loc: ChainLoc::new(gc_node_id, disk, chain.chain_id),
                        chain,
                    });
                }
            }
        }
    }
    heads.sort_by_key(|head| head.loc);
    heads
}

/// First local-head entry of `chain_id` across all disks, in deterministic
/// `(gc_node_id, storage_node_id, disk_index)` order.
fn find_chain_head<'a>(
    status: &'a HashMap<u32, GcNodeDiskStatus>,
    chain_id: u32,
) -> Option<(ChainLoc, &'a GcChainSummary)> {
    for (gc_node_id, gcs) in sorted_gc_entries(status) {
        for disk in sorted_disks(gcs) {
            for chain in &disk.chains {
                if chain.chain_id == chain_id && chain.is_local_head {
                    return Some((ChainLoc::new(gc_node_id, disk, chain_id), chain));
                }
            }
        }
    }
    None
}

/// First entry (head or non-head) of `chain_id` across all disks, in
/// deterministic `(gc_node_id, storage_node_id, disk_index)` order.
fn find_chain_any<'a>(
    status: &'a HashMap<u32, GcNodeDiskStatus>,
    chain_id: u32,
) -> Option<(ChainLoc, &'a GcChainSummary)> {
    for (gc_node_id, gcs) in sorted_gc_entries(status) {
        for disk in sorted_disks(gcs) {
            for chain in &disk.chains {
                if chain.chain_id == chain_id {
                    return Some((ChainLoc::new(gc_node_id, disk, chain_id), chain));
                }
            }
        }
    }
    None
}

/// Resolve which `GcChainSummary` to display for `chain_id`, mirroring the GC
/// chain detail page:
///
/// 1. `gc_chain_index[chain_id]` exists and is a local-head entry → use it.
/// 2. index entry exists but is not a local-head entry → look for a local-head
///    entry on any disk; fall back to the index entry.
/// 3. no index entry → first entry (head or non-head) found on any disk.
/// 4. not found anywhere → `None`.
///
/// Returns `(summary, origin, head location)`. The origin is `"index"` when the
/// summary is the cluster-wide index entry and `"disk"` when it was read from a
/// worker snapshot.
fn resolve_chain<'a>(
    status: &'a HashMap<u32, GcNodeDiskStatus>,
    chain_index: &'a HashMap<u32, GcChainSummary>,
    chain_id: u32,
) -> Option<(&'a GcChainSummary, &'static str, Option<ChainLoc>)> {
    let head = find_chain_head(status, chain_id);
    let head_location = head.map(|(loc, _)| loc);
    match chain_index.get(&chain_id) {
        Some(index_entry) if index_entry.is_local_head => {
            Some((index_entry, "index", head_location))
        }
        Some(index_entry) => match head {
            Some((_, head_chain)) => Some((head_chain, "disk", head_location)),
            None => Some((index_entry, "index", head_location)),
        },
        None => find_chain_any(status, chain_id).map(|(_, chain)| (chain, "disk", head_location)),
    }
}

/// Resolve a chain entry found on a disk to the entry that carries its real
/// scan data.
///
/// Local-head entries are authoritative (`"disk"`). Non-head entries are
/// skeletons, so they are replaced by the cluster-wide index entry when one
/// exists (`"index"`); otherwise the skeleton is returned as-is (`"disk"`).
fn resolve_disk_chain<'a>(
    chain: &'a GcChainSummary,
    chain_index: &'a HashMap<u32, GcChainSummary>,
) -> (&'a GcChainSummary, &'static str) {
    if chain.is_local_head {
        return (chain, "disk");
    }
    match chain_index.get(&chain.chain_id) {
        Some(index_entry) => (index_entry, "index"),
        None => (chain, "disk"),
    }
}

// ---------------------------------------------------------------------------
// Timestamp / state / numeric helpers
// ---------------------------------------------------------------------------

/// True when a producer `UtcTime` string means "never set": empty, or the
/// producer-local rendering of the Unix epoch (`1970-01-01 ...` / `1969-12-31
/// ...` west of UTC). Such values must not be exposed as real timestamps.
fn is_unset_time(raw: &str) -> bool {
    raw.is_empty() || raw.starts_with("1970-01-01") || raw.starts_with("1969-12-31")
}

/// A non-empty, non-epoch timestamp, or `None`.
fn time_opt(raw: &str) -> Option<&str> {
    if is_unset_time(raw) {
        None
    } else {
        Some(raw)
    }
}

/// Serialize a producer timestamp, mapping unset/epoch values to `null`.
fn time_model(raw: &str) -> Option<String> {
    time_opt(raw).map(str::to_string)
}

/// Normalized state name: the producer's empty state (`""`) means `IDLE`.
fn state_str(raw: &str) -> &str {
    if raw.is_empty() {
        "IDLE"
    } else {
        raw
    }
}

/// Whether a local-head chain is currently doing GC work (the pages' "active"
/// definition: anything but idle).
fn is_active_state(raw: &str) -> bool {
    !matches!(raw, "" | "IDLE")
}

fn new_chain_states() -> BTreeMap<String, u32> {
    BASE_CHAIN_STATES
        .iter()
        .map(|state| ((*state).to_string(), 0u32))
        .collect()
}

fn add_chain_state(states: &mut BTreeMap<String, u32>, state: &str) {
    *states.entry(state_str(state).to_string()).or_insert(0) += 1;
}

/// Per-state counts over the local-head chains of the given iterator.
fn local_head_chain_states<'a>(
    chains: impl IntoIterator<Item = &'a GcChainSummary>,
) -> BTreeMap<String, u32> {
    let mut states = new_chain_states();
    for chain in chains {
        if chain.is_local_head {
            add_chain_state(&mut states, &chain.state);
        }
    }
    states
}

/// Chain usage percentage: `total_size / capacity_limit * 100`, 0 when the limit
/// is 0.
fn chain_usage_pct(chain: &GcChainSummary) -> f64 {
    dto::usage_pct(chain.total_size, chain.capacity_limit)
}

/// Bytes actually used on a disk (`capacity - free`, saturating).
fn disk_used_bytes(disk: &GcDiskStatus) -> u64 {
    dto::used_bytes(disk.disk_capacity, disk.disk_free)
}

fn disk_usage_pct(disk: &GcDiskStatus) -> f64 {
    dto::usage_pct(disk_used_bytes(disk), disk.disk_capacity)
}

/// `capacity_limit_bytes` of a disk: the sum of its chains' per-chain capacity
/// limits (the only disk-level capacity-limit aggregate available from the
/// snapshot).
fn disk_capacity_limit(disk: &GcDiskStatus) -> u64 {
    disk.chains
        .iter()
        .fold(0u64, |acc, chain| acc.saturating_add(chain.capacity_limit))
}

/// Approximate merge of per-chain TDigest summaries: arithmetic mean of every
/// percentile and the max of the maxima. This is explicitly an approximation —
/// a real TDigest merge is not possible from the reduced distributions (same
/// rule as the GC pages' `agg_dist`).
fn agg_dist(dists: &[Distribution]) -> Distribution {
    if dists.is_empty() {
        return Distribution::default();
    }
    let n = dists.len() as f32;
    let mut min = 0.0f32;
    let mut p25 = 0.0f32;
    let mut p50 = 0.0f32;
    let mut p75 = 0.0f32;
    let mut p90 = 0.0f32;
    let mut p99 = 0.0f32;
    let mut max = f32::MIN;
    for dist in dists {
        min += dist.min;
        p25 += dist.p25;
        p50 += dist.p50;
        p75 += dist.p75;
        p90 += dist.p90;
        p99 += dist.p99;
        max = max.max(dist.max);
    }
    Distribution {
        min: min / n,
        p25: p25 / n,
        p50: p50 / n,
        p75: p75 / n,
        p90: p90 / n,
        p99: p99 / n,
        max,
    }
}

fn dist_model(dist: &Distribution) -> DistributionDto {
    DistributionDto::from_dist(dist)
}

/// Weighted mean of per-chain zero-access blob ratios.
///
/// The caller accumulates `Σ ratio_i · weight_i` as `f64` (avoiding the
/// precision loss of adding many `f32` products) and passes the total weight;
/// this divides by the total weight and returns 0 when it is zero. Table-level
/// callers weight by `access_count_samples` (the ratio's scan-time denominator,
/// which eviction does not reduce); hotspot-level callers weight by the
/// hotspot's `blob_count`, which is already its scan-time count.
fn weighted_zero_ratio(weighted_sum: f64, total_weight: u64) -> f32 {
    if total_weight == 0 {
        0.0
    } else {
        (weighted_sum / total_weight as f64) as f32
    }
}

/// Age in days of an access timestamp relative to now; `None` for unset/epoch
/// or unparsable values. Mirrors the Table Summary "Max Blob Age" column.
fn max_blob_age_days(raw: &str) -> Option<f64> {
    if is_unset_time(raw) {
        return None;
    }
    let parsed = chrono::NaiveDateTime::parse_from_str(raw, "%Y-%m-%d %H:%M:%S%.f")
        .or_else(|_| chrono::NaiveDateTime::parse_from_str(raw, "%Y-%m-%d %H:%M:%S"))
        .ok()?;
    let now = chrono::Local::now().naive_local();
    let age_secs = (now - parsed).num_seconds().max(0) as f64;
    Some(age_secs / 86400.0)
}

/// `blob_count_by_size` keyed by the blob size in bytes as a decimal string (the
/// producer's wire key). The producer's keys are preserved verbatim except for
/// normalization to their decimal form; JSON object member order is not
/// significant and is deterministic for a given snapshot.
fn blob_count_by_size(by_size: &HashMap<String, u64>) -> BTreeMap<String, u64> {
    let mut sizes: Vec<(u64, u64)> = by_size
        .iter()
        .map(|(size, count)| (size.parse::<u64>().unwrap_or(0), *count))
        .collect();
    sizes.sort_by_key(|(size, _)| *size);
    let mut counts = BTreeMap::new();
    for (size, count) in sizes {
        counts.insert(size.to_string(), count);
    }
    counts
}

fn gc_durations(chain: &GcChainSummary) -> GcDurations {
    GcDurations {
        list_ms: chain.last_list_duration_ms,
        merge_ms: chain.last_merge_duration_ms,
        gc_ms: chain.last_gc_duration_ms,
    }
}

// ---------------------------------------------------------------------------
// GC status overview
// ---------------------------------------------------------------------------

/// The "GC Summary" card: totals over every local-head chain of every worker.
fn gc_summary(status: &HashMap<u32, GcNodeDiskStatus>) -> GcSummary {
    let heads = head_chains(status);
    let total_chains = heads.len() as u64;
    let states = local_head_chain_states(heads.iter().map(|head| head.chain));

    // Ties keep the first chain in `ChainLoc` order, which keeps the response
    // deterministic (the page picks an arbitrary HashMap entry on ties).
    let mut max_usage: Option<(f64, ChainLoc, u64)> = None;
    let mut oldest_scan: Option<(&str, ChainLoc)> = None;
    let mut max_eviction: Option<(u64, ChainLoc)> = None;
    for head in &heads {
        let pct = chain_usage_pct(head.chain);
        if max_usage.as_ref().is_none_or(|(best, _, _)| pct > *best) {
            max_usage = Some((pct, head.loc, head.chain.total_size));
        }
        if let Some(scan_start) = time_opt(&head.chain.scan_start_time) {
            if oldest_scan
                .as_ref()
                .is_none_or(|(best, _)| scan_start < *best)
            {
                oldest_scan = Some((scan_start, head.loc));
            }
        }
        if head.chain.evicted_size > 0
            && max_eviction
                .as_ref()
                .is_none_or(|(best, _)| head.chain.evicted_size > *best)
        {
            max_eviction = Some((head.chain.evicted_size, head.loc));
        }
    }

    let max_usage = max_usage.map(|(usage_pct, loc, total_size_bytes)| GcChainUsageRef {
        gc_node_id: loc.gc_node_id,
        storage_node_id: loc.storage_node_id,
        disk_index: loc.disk_index,
        chain_id: loc.chain_id,
        usage_pct,
        total_size_bytes,
    });

    let oldest_scan = oldest_scan.map(|(scan_start_time, loc)| GcChainScanRef {
        gc_node_id: loc.gc_node_id,
        storage_node_id: loc.storage_node_id,
        disk_index: loc.disk_index,
        chain_id: loc.chain_id,
        scan_start_time: scan_start_time.to_string(),
    });

    let max_eviction = max_eviction.map(|(evicted_size_bytes, loc)| GcChainEvictionRef {
        gc_node_id: loc.gc_node_id,
        storage_node_id: loc.storage_node_id,
        disk_index: loc.disk_index,
        chain_id: loc.chain_id,
        evicted_size_bytes,
    });

    GcSummary {
        total_chains,
        chain_states: states,
        max_usage,
        oldest_scan,
        max_eviction,
    }
}

/// The "Table Summary" card: per-table aggregation over all local-head chains,
/// rows sorted by table name.
fn table_summary(status: &HashMap<u32, GcNodeDiskStatus>) -> Vec<GcTableSummaryRow> {
    #[derive(Default)]
    struct TableAgg {
        blob_count: u64,
        total_size: u64,
        /// Max `oldest_access_time` as a string (timestamps are lexicographically
        /// sortable); the chain that produced it is kept for the link field.
        max_oldest: String,
        max_oldest_chain_id: Option<u32>,
        max_newest: String,
        reuse_age: Vec<Distribution>,
        state_reuse_age: Vec<Distribution>,
        /// Per-chain access-count distributions (no `max > 0` filter: all-zero
        /// is a valid observation).
        access_count: Vec<Distribution>,
        /// `Σ access_count_samples_i` (the merged zero ratio's weight).
        access_count_samples: u64,
        /// `Σ ratio_i · access_count_samples_i`, divided by the weight sum.
        zero_ratio_weighted: f64,
    }

    let mut agg: BTreeMap<String, TableAgg> = BTreeMap::new();
    for head in head_chains(status) {
        for stats in &head.chain.table_stats {
            let entry = agg.entry(stats.table.clone()).or_default();
            entry.blob_count = entry.blob_count.saturating_add(stats.blob_count);
            entry.total_size = entry.total_size.saturating_add(stats.total_size);
            // The pages filter zero distributions before aggregating reuse age.
            if stats.reuse_age_distribution.max > 0.0 {
                entry.reuse_age.push(stats.reuse_age_distribution.clone());
            }
            if stats.state_reuse_age_distribution.max > 0.0 {
                entry
                    .state_reuse_age
                    .push(stats.state_reuse_age_distribution.clone());
            }
            entry
                .access_count
                .push(stats.access_count_distribution.clone());
            entry.access_count_samples = entry
                .access_count_samples
                .saturating_add(stats.access_count_samples);
            entry.zero_ratio_weighted +=
                f64::from(stats.zero_access_count_ratio) * stats.access_count_samples as f64;
            if !stats.oldest_access_time.is_empty()
                && (entry.max_oldest.is_empty() || stats.oldest_access_time > entry.max_oldest)
            {
                entry.max_oldest = stats.oldest_access_time.clone();
                entry.max_oldest_chain_id = Some(head.loc.chain_id);
            }
            if !stats.newest_access_time.is_empty()
                && (entry.max_newest.is_empty() || stats.newest_access_time > entry.max_newest)
            {
                entry.max_newest = stats.newest_access_time.clone();
            }
        }
    }

    agg.into_iter()
        .map(|(table, entry)| {
            let oldest_is_set = !is_unset_time(&entry.max_oldest);
            GcTableSummaryRow {
                table,
                total_blobs: entry.blob_count,
                total_size_bytes: entry.total_size,
                oldest_access_time: time_model(&entry.max_oldest),
                newest_access_time: time_model(&entry.max_newest),
                max_blob_age_days: max_blob_age_days(&entry.max_oldest),
                oldest_access_chain_id: if oldest_is_set {
                    entry.max_oldest_chain_id
                } else {
                    None
                },
                reuse_age: dist_model(&agg_dist(&entry.reuse_age)),
                state_reuse_age: dist_model(&agg_dist(&entry.state_reuse_age)),
                access_count: dist_model(&agg_dist(&entry.access_count)),
                zero_access_count_ratio: weighted_zero_ratio(
                    entry.zero_ratio_weighted,
                    entry.access_count_samples,
                ),
            }
        })
        .collect()
}

/// The "Hotspot Roots" table: hotspots of all local-head chains merged by
/// `(table, root)`, ranked by aggregated size, top 50.
fn hotspot_roots(status: &HashMap<u32, GcNodeDiskStatus>) -> Vec<GcHotspotRootRow> {
    #[derive(Default)]
    struct RootAgg {
        blob_count: u64,
        total_size: u64,
        /// First non-empty user in deterministic traversal order.
        user: String,
        age: Vec<Distribution>,
        access_count: Vec<Distribution>,
        /// `Σ ratio_i · blob_count_i`, divided by the weight sum.
        zero_ratio_weighted: f64,
        /// Per-chain contribution: `chain_id -> Σ total_size`.
        chains: BTreeMap<u32, u64>,
    }

    let mut agg: BTreeMap<(String, String), RootAgg> = BTreeMap::new();
    for head in head_chains(status) {
        for stats in &head.chain.table_stats {
            for hotspot in &stats.hotspots {
                let entry = agg
                    .entry((stats.table.clone(), hotspot.root.clone()))
                    .or_default();
                entry.blob_count = entry.blob_count.saturating_add(hotspot.blob_count);
                entry.total_size = entry.total_size.saturating_add(hotspot.total_size);
                if entry.user.is_empty() && !hotspot.user.is_empty() {
                    entry.user = hotspot.user.clone();
                }
                // The pages push every distribution unconditionally here.
                entry.age.push(hotspot.age_distribution.clone());
                entry
                    .access_count
                    .push(hotspot.access_count_distribution.clone());
                entry.zero_ratio_weighted +=
                    f64::from(hotspot.zero_access_count_ratio) * hotspot.blob_count as f64;
                let chain_size = entry.chains.entry(head.loc.chain_id).or_insert(0);
                *chain_size = chain_size.saturating_add(hotspot.total_size);
            }
        }
    }

    let mut rows: Vec<((String, String), RootAgg)> = agg.into_iter().collect();
    rows.sort_by(|a, b| {
        b.1.total_size
            .cmp(&a.1.total_size)
            .then_with(|| a.0.cmp(&b.0))
    });
    rows.truncate(HOTSPOT_LIMIT);

    rows.into_iter()
        .enumerate()
        .map(|(index, ((table, root), entry))| {
            let mut chains: Vec<(u32, u64)> = entry.chains.into_iter().collect();
            chains.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
            let chains: Vec<GcHotspotChainRef> = chains
                .into_iter()
                .map(|(chain_id, total_size_bytes)| GcHotspotChainRef {
                    chain_id,
                    total_size_bytes,
                })
                .collect();
            GcHotspotRootRow {
                rank: index + 1,
                table,
                root,
                user: entry.user,
                blob_count: entry.blob_count,
                total_size_bytes: entry.total_size,
                age_distribution: dist_model(&agg_dist(&entry.age)),
                access_count_distribution: dist_model(&agg_dist(&entry.access_count)),
                zero_access_count_ratio: weighted_zero_ratio(
                    entry.zero_ratio_weighted,
                    entry.blob_count,
                ),
                chains,
            }
        })
        .collect()
}

/// Active (non-idle) local-head chains, optionally restricted to one worker.
/// Rows are sorted by chain id, then by [`ChainLoc`].
fn active_chain_rows(
    status: &HashMap<u32, GcNodeDiskStatus>,
    only_gc_node: Option<u32>,
) -> Vec<GcActiveChainRow> {
    let mut rows: Vec<HeadChain<'_>> = head_chains(status)
        .into_iter()
        .filter(|head| only_gc_node.is_none_or(|id| head.loc.gc_node_id == id))
        .filter(|head| is_active_state(&head.chain.state))
        .collect();
    rows.sort_by(|a, b| {
        a.loc
            .chain_id
            .cmp(&b.loc.chain_id)
            .then_with(|| a.loc.cmp(&b.loc))
    });

    rows.into_iter()
        .map(|head| {
            let chain = head.chain;
            GcActiveChainRow {
                chain_id: head.loc.chain_id,
                state: state_str(&chain.state).to_string(),
                gc_node_id: head.loc.gc_node_id,
                storage_node_id: head.loc.storage_node_id,
                disk_index: head.loc.disk_index,
                capacity_limit_bytes: chain.capacity_limit,
                total_size_bytes: chain.total_size,
                usage_pct: chain_usage_pct(chain),
                total_blobs: chain.total_blobs,
                scan_start_time: time_model(&chain.scan_start_time),
                durations: gc_durations(chain),
                evicted_blobs: chain.evicted_blobs,
                evicted_size_bytes: chain.evicted_size,
                skipped_blobs: chain.skipped_blobs,
                last_gc_time: time_model(&chain.last_gc_time),
                // Raw error text (empty when there is none); errors use the
                // separate `chain_errors` list.
                last_error: chain.last_error.clone(),
                last_error_time: time_model(&chain.last_error_time),
            }
        })
        .collect()
}

/// Chains with a non-empty `last_error`, optionally restricted to one worker.
/// Rows are sorted by chain id, then by [`ChainLoc`].
fn chain_error_rows(
    status: &HashMap<u32, GcNodeDiskStatus>,
    only_gc_node: Option<u32>,
) -> Vec<GcChainErrorRow> {
    let mut rows: Vec<HeadChain<'_>> = head_chains(status)
        .into_iter()
        .filter(|head| only_gc_node.is_none_or(|id| head.loc.gc_node_id == id))
        .filter(|head| !head.chain.last_error.is_empty())
        .collect();
    rows.sort_by(|a, b| {
        a.loc
            .chain_id
            .cmp(&b.loc.chain_id)
            .then_with(|| a.loc.cmp(&b.loc))
    });

    rows.into_iter()
        .map(|head| GcChainErrorRow {
            chain_id: head.loc.chain_id,
            gc_node_id: head.loc.gc_node_id,
            storage_node_id: head.loc.storage_node_id,
            disk_index: head.loc.disk_index,
            error_time: time_model(&head.chain.last_error_time),
            error: head.chain.last_error.clone(),
        })
        .collect()
}

/// GC workers from routing info with their one-line disk/chain summary.
///
/// Returns `(total, failed, rows)`; rows are sorted by node id.
///
/// `failed` counts GC worker nodes without a usable cached disk snapshot: never
/// polled, last poll failed (a failed poll clears the worker's disk list), or
/// the worker reported no disks.
fn gc_worker_rows(
    info: &RoutingInfo,
    status: &HashMap<u32, GcNodeDiskStatus>,
) -> (usize, usize, Vec<GcWorkerRow>) {
    let mut nodes: Vec<(u32, &NodeInfo)> = info
        .nodes
        .iter()
        .filter_map(|(key, node)| key.parse::<u32>().ok().map(|id| (id, node)))
        .filter(|(_, node)| node.node_type == NodeType::GcWorker)
        .collect();
    nodes.sort_by_key(|(node_id, _)| *node_id);

    let total = nodes.len();
    let mut failed = 0usize;
    let mut rows = Vec::with_capacity(nodes.len());
    for (node_id, node) in nodes {
        let gcs = status.get(&node_id);
        if gcs.map_or(true, |gcs| gcs.disks.is_empty()) {
            failed += 1;
        }
        let (disk_count, total_chains, capacity, free, chain_states) = match gcs {
            Some(gcs) => {
                let capacity = gcs
                    .disks
                    .iter()
                    .fold(0u64, |acc, disk| acc.saturating_add(disk.disk_capacity));
                let free = gcs
                    .disks
                    .iter()
                    .fold(0u64, |acc, disk| acc.saturating_add(disk.disk_free));
                let total_chains = gcs.disks.iter().fold(0u64, |acc, disk| {
                    acc.saturating_add(u64::from(disk.total_chains))
                });
                let states =
                    local_head_chain_states(gcs.disks.iter().flat_map(|disk| disk.chains.iter()));
                (gcs.disks.len(), total_chains, capacity, free, states)
            }
            None => (0, 0, 0, 0, new_chain_states()),
        };
        let used = dto::used_bytes(capacity, free);
        rows.push(GcWorkerRow {
            node_id,
            hostname: node.app.hostname.clone(),
            status: components::node_status_str(&node.status),
            config_version: node.config_version,
            config_status: components::config_status_str(&node.config_status),
            disk_count,
            total_chains,
            chain_states,
            capacity_bytes: capacity,
            free_bytes: free,
            used_bytes: used,
            usage_pct: dto::usage_pct(used, capacity),
            fetched_at: gcs.and_then(|gcs| time_model(&gcs.fetched_at)),
            last_error: gcs.and_then(|gcs| gcs.last_error.clone()),
        });
    }
    (total, failed, rows)
}

// ---------------------------------------------------------------------------
// GC worker / disk detail
// ---------------------------------------------------------------------------

/// The worker's aggregate "Disk Status" card.
fn disk_status_card(gcs: &GcNodeDiskStatus) -> GcDiskStatusCard {
    let capacity = gcs
        .disks
        .iter()
        .fold(0u64, |acc, disk| acc.saturating_add(disk.disk_capacity));
    let free = gcs
        .disks
        .iter()
        .fold(0u64, |acc, disk| acc.saturating_add(disk.disk_free));
    let total_chains = gcs.disks.iter().fold(0u64, |acc, disk| {
        acc.saturating_add(u64::from(disk.total_chains))
    });
    let local_head_chains = gcs.disks.iter().fold(0u64, |acc, disk| {
        acc.saturating_add(u64::from(disk.local_head_chains))
    });
    let used = dto::used_bytes(capacity, free);
    GcDiskStatusCard {
        fetched_at: time_model(&gcs.fetched_at),
        last_error: gcs.last_error.clone(),
        disk_count: gcs.disks.len(),
        total_chains,
        local_head_chains,
        capacity_bytes: capacity,
        free_bytes: free,
        used_bytes: used,
        usage_pct: dto::usage_pct(used, capacity),
        chain_states: local_head_chain_states(gcs.disks.iter().flat_map(|disk| disk.chains.iter())),
    }
}

/// One row of the GC worker "Disks" table.
///
/// Contains the raw `GcDiskStatus` scalar fields (its `chains` array is not
/// repeated here; per-chain data is served by the disk detail endpoint) plus the
/// derived aggregates the page computes.
fn gc_disk_row(disk: &GcDiskStatus) -> GcDiskRow {
    let used = disk_used_bytes(disk);
    let active_chains = disk
        .chains
        .iter()
        .filter(|chain| chain.is_local_head && is_active_state(&chain.state))
        .count();

    // Top chains by usage, ties by chain id (deterministic).
    let mut top: Vec<&GcChainSummary> = disk.chains.iter().collect();
    top.sort_by(|a, b| {
        chain_usage_pct(b)
            .total_cmp(&chain_usage_pct(a))
            .then_with(|| a.chain_id.cmp(&b.chain_id))
    });
    top.truncate(DISK_TOP_CHAINS);
    let top_chains: Vec<GcTopChainRow> = top
        .into_iter()
        .map(|chain| GcTopChainRow {
            chain_id: chain.chain_id,
            usage_pct: chain_usage_pct(chain),
        })
        .collect();

    GcDiskRow {
        // Raw `GcDiskStatus` scalars.
        node_id: disk.node_id,
        disk_index: disk.disk_index,
        disk_path: disk.disk_path.clone(),
        disk_capacity: disk.disk_capacity,
        disk_free: disk.disk_free,
        total_chains: disk.total_chains,
        local_head_chains: disk.local_head_chains,
        ec_target_used_size: disk.ec_target_used_size,
        last_update_time: time_model(&disk.last_update_time),
        // Derived aggregates.
        path: disk.disk_path.clone(),
        capacity_limit_bytes: disk_capacity_limit(disk),
        free_bytes: disk.disk_free,
        used_bytes: used,
        usage_pct: disk_usage_pct(disk),
        chain_states: local_head_chain_states(disk.chains.iter()),
        chain_count: disk.chains.len(),
        active_chains,
        top_chains,
    }
}

/// One chain row of the GC disk detail page: the role as reported for this disk
/// plus the resolved scan data (see [`resolve_disk_chain`]).
fn resolved_chain_row(
    role: &GcChainSummary,
    resolved: &GcChainSummary,
    resolved_from: &'static str,
) -> GcResolvedChainRow {
    GcResolvedChainRow {
        chain_id: role.chain_id,
        is_local_head: role.is_local_head,
        resolved_from,
        state: state_str(&resolved.state).to_string(),
        capacity_limit_bytes: resolved.capacity_limit,
        total_size_bytes: resolved.total_size,
        usage_pct: chain_usage_pct(resolved),
        total_blobs: resolved.total_blobs,
        scan_start_time: time_model(&resolved.scan_start_time),
        table_stats: table_stats_rows(&resolved.table_stats, resolved.capacity_limit),
        durations: gc_durations(resolved),
        last_gc_time: time_model(&resolved.last_gc_time),
        evicted_blobs: resolved.evicted_blobs,
        evicted_size_bytes: resolved.evicted_size,
        skipped_blobs: resolved.skipped_blobs,
        last_error: resolved.last_error.clone(),
        last_error_time: time_model(&resolved.last_error_time),
    }
}

/// Normalized per-table breakdown rows, sorted by size descending then table
/// name. `usage_pct` is relative to the owning chain's capacity limit.
fn table_stats_rows(stats: &[GcTableStats], capacity_limit: u64) -> Vec<GcTableStatsRow> {
    let mut sorted: Vec<&GcTableStats> = stats.iter().collect();
    sorted.sort_by(|a, b| {
        b.total_size
            .cmp(&a.total_size)
            .then_with(|| a.table.cmp(&b.table))
    });
    sorted
        .into_iter()
        .map(|stats| GcTableStatsRow {
            table: stats.table.clone(),
            blob_count: stats.blob_count,
            total_size_bytes: stats.total_size,
            usage_pct: dto::usage_pct(stats.total_size, capacity_limit),
            oldest_access_time: time_model(&stats.oldest_access_time),
            newest_access_time: time_model(&stats.newest_access_time),
            reuse_age: dist_model(&stats.reuse_age_distribution),
            state_reuse_age: dist_model(&stats.state_reuse_age_distribution),
            access_count: dist_model(&stats.access_count_distribution),
            zero_access_count_ratio: stats.zero_access_count_ratio,
            blob_count_by_size: blob_count_by_size(&stats.blob_count_by_size),
        })
        .collect()
}

/// The raw chain summary, with unset timestamps normalized to `null`, unset
/// `table_stats` replaced by the normalized per-table rows (the same data as the
/// top-level `tables` array) and the derived `usage_pct`/`total_size_bytes`
/// added.
fn chain_summary_model(chain: &GcChainSummary, tables: &[GcTableStatsRow]) -> GcChainSummaryModel {
    GcChainSummaryModel {
        chain_id: chain.chain_id,
        is_local_head: chain.is_local_head,
        state: state_str(&chain.state).to_string(),
        scan_start_time: time_model(&chain.scan_start_time),
        total_blobs: chain.total_blobs,
        total_size: chain.total_size,
        total_size_bytes: chain.total_size,
        capacity_limit: chain.capacity_limit,
        last_list_duration_ms: chain.last_list_duration_ms,
        last_merge_duration_ms: chain.last_merge_duration_ms,
        last_gc_start_time: time_model(&chain.last_gc_start_time),
        last_gc_duration_ms: chain.last_gc_duration_ms,
        evicted_blobs: chain.evicted_blobs,
        evicted_size: chain.evicted_size,
        skipped_blobs: chain.skipped_blobs,
        last_gc_time: time_model(&chain.last_gc_time),
        last_error: chain.last_error.clone(),
        last_error_time: time_model(&chain.last_error_time),
        delete_boost_active: chain.delete_boost_active,
        delete_boost_batch_size: chain.delete_boost_batch_size,
        delete_boost_concurrency: chain.delete_boost_concurrency,
        delete_boost_evict_size_limit: chain.delete_boost_evict_size_limit,
        delete_boost_max_batch_ratio: chain.delete_boost_max_batch_ratio,
        usage_pct: chain_usage_pct(chain),
        table_stats: tables.to_vec(),
    }
}

/// All hotspots of a chain's tables, flattened, sorted by size descending and
/// truncated to the 50 largest. `pct_of_table` is relative to the table that
/// contained the hotspot.
fn chain_hotspot_rows(chain: &GcChainSummary) -> Vec<GcChainHotspotRow> {
    struct Row {
        table: String,
        root: String,
        user: String,
        blob_count: u64,
        total_size: u64,
        table_total_size: u64,
        age: Distribution,
        access_count: Distribution,
        zero_access_count_ratio: f32,
    }

    let mut rows: Vec<Row> = Vec::new();
    for stats in &chain.table_stats {
        for hotspot in &stats.hotspots {
            rows.push(Row {
                table: stats.table.clone(),
                root: hotspot.root.clone(),
                user: hotspot.user.clone(),
                blob_count: hotspot.blob_count,
                total_size: hotspot.total_size,
                table_total_size: stats.total_size,
                age: hotspot.age_distribution.clone(),
                access_count: hotspot.access_count_distribution.clone(),
                zero_access_count_ratio: hotspot.zero_access_count_ratio,
            });
        }
    }
    rows.sort_by(|a, b| {
        b.total_size
            .cmp(&a.total_size)
            .then_with(|| a.table.cmp(&b.table))
            .then_with(|| a.root.cmp(&b.root))
    });
    rows.truncate(HOTSPOT_LIMIT);

    rows.into_iter()
        .map(|row| GcChainHotspotRow {
            table: row.table,
            root: row.root,
            user: row.user,
            blob_count: row.blob_count,
            total_size_bytes: row.total_size,
            pct_of_table: dto::usage_pct(row.total_size, row.table_total_size),
            age_distribution: dist_model(&row.age),
            access_count_distribution: dist_model(&row.access_count),
            zero_access_count_ratio: row.zero_access_count_ratio,
        })
        .collect()
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use hf3fs_client::HotspotEntry;
    use serde_json::{json, to_value, Value};

    use super::*;

    /// Serialize a response model list and unwrap it into its JSON array
    /// elements.
    fn array_of(value: Value) -> Vec<Value> {
        value.as_array().unwrap().clone()
    }

    /// Assert the schema property names of a response model (order-insensitive).
    fn assert_props(schemas: &Value, name: &str, expected: &[&str]) {
        let properties = schemas[name]["properties"]
            .as_object()
            .unwrap_or_else(|| panic!("missing schema {name}"));
        let mut names: Vec<&str> = properties.keys().map(String::as_str).collect();
        names.sort_unstable();
        let mut expected = expected.to_vec();
        expected.sort_unstable();
        assert_eq!(names, expected, "unexpected property set for {name}");
    }

    fn dist(min: f32, p50: f32, max: f32) -> Distribution {
        Distribution {
            min,
            p25: min,
            p50,
            p75: p50,
            p90: p50,
            p99: max,
            max,
        }
    }

    fn chain(id: u32, is_local_head: bool, total_size: u64, capacity_limit: u64) -> GcChainSummary {
        GcChainSummary {
            chain_id: id,
            is_local_head,
            total_size,
            capacity_limit,
            ..Default::default()
        }
    }

    fn disk(storage_node_id: u32, disk_index: u32, chains: Vec<GcChainSummary>) -> GcDiskStatus {
        GcDiskStatus {
            node_id: storage_node_id,
            disk_index,
            chains,
            ..Default::default()
        }
    }

    fn worker(disks: Vec<GcDiskStatus>) -> GcNodeDiskStatus {
        GcNodeDiskStatus {
            disks,
            fetched_at: "2026-01-02 03:04:05".to_string(),
            last_error: None,
        }
    }

    /// Fixture for a per-chain table row. `access_count_samples` defaults to
    /// `blob_count` so fixtures are coherent; tests that care about the
    /// scan-time sample count versus the retained blob count override it.
    fn table_stats(
        table: &str,
        blob_count: u64,
        total_size: u64,
        oldest: &str,
        reuse: Distribution,
    ) -> GcTableStats {
        GcTableStats {
            table: table.to_string(),
            blob_count,
            total_size,
            oldest_access_time: oldest.to_string(),
            newest_access_time: oldest.to_string(),
            reuse_age_distribution: reuse,
            access_count_samples: blob_count,
            ..Default::default()
        }
    }

    fn hotspot(root: &str, blob_count: u64, total_size: u64, user: &str) -> HotspotEntry {
        HotspotEntry {
            root: root.to_string(),
            blob_count,
            total_size,
            user: user.to_string(),
            age_distribution: dist(1.0, 2.0, 3.0),
            access_count_distribution: dist(1.0, 1.0, 1.0),
            zero_access_count_ratio: 0.0,
        }
    }

    #[test]
    fn unset_timestamps_are_null() {
        assert!(is_unset_time(""));
        assert!(is_unset_time("1970-01-01 00:00:00.000"));
        assert!(is_unset_time("1969-12-31 23:59:59"));
        assert!(!is_unset_time("2026-01-02 03:04:05"));
        assert_eq!(time_model(""), None);
        assert_eq!(time_model("1970-01-01 00:00:00"), None);
        assert_eq!(
            time_model("2026-01-02 03:04:05"),
            Some("2026-01-02 03:04:05".to_string())
        );
    }

    #[test]
    fn agg_dist_is_an_approximate_mean_of_percentiles() {
        let merged = agg_dist(&[dist(0.0, 10.0, 20.0), dist(2.0, 20.0, 40.0)]);
        assert!((merged.min - 1.0).abs() < 1e-6);
        assert!((merged.p50 - 15.0).abs() < 1e-6);
        assert!((merged.p99 - 30.0).abs() < 1e-6, "p99 is averaged");
        assert!((merged.max - 40.0).abs() < 1e-6, "max is the max of maxima");

        let empty = agg_dist(&[]);
        assert_eq!(empty.max, 0.0);
        assert_eq!(empty.p50, 0.0);
    }

    #[test]
    fn chain_and_disk_usage_percentages() {
        let head = chain(1, true, 25, 100);
        assert!((chain_usage_pct(&head) - 25.0).abs() < 1e-9);
        assert_eq!(chain_usage_pct(&chain(1, true, 25, 0)), 0.0);

        let disk = GcDiskStatus {
            disk_capacity: 200,
            disk_free: 50,
            ..Default::default()
        };
        assert_eq!(disk_used_bytes(&disk), 150);
        assert!((disk_usage_pct(&disk) - 75.0).abs() < 1e-9);
        let empty_disk = GcDiskStatus::default();
        assert_eq!(disk_used_bytes(&empty_disk), 0);
        assert_eq!(disk_usage_pct(&empty_disk), 0.0);
    }

    #[test]
    fn chain_state_maps_always_have_the_base_keys() {
        let chains = vec![
            chain(1, true, 0, 0),
            GcChainSummary {
                chain_id: 2,
                is_local_head: true,
                state: "LISTING".to_string(),
                ..Default::default()
            },
            GcChainSummary {
                chain_id: 3,
                is_local_head: false,
                state: "MERGING".to_string(),
                ..Default::default()
            },
        ];
        let states = local_head_chain_states(chains.iter());
        assert_eq!(states.get("IDLE"), Some(&1));
        assert_eq!(states.get("LISTING"), Some(&1));
        assert_eq!(states.get("MERGING"), Some(&0));
        assert_eq!(states.get("EVICTING"), Some(&0));
        assert_eq!(state_str(""), "IDLE");
        assert!(!is_active_state(""));
        assert!(!is_active_state("IDLE"));
        assert!(is_active_state("EVICTING"));
    }

    #[test]
    fn head_chains_are_sorted_deterministically() {
        let mut status = HashMap::new();
        status.insert(
            20,
            worker(vec![disk(
                7,
                0,
                vec![chain(5, true, 5, 10), chain(6, false, 0, 10)],
            )]),
        );
        status.insert(10, worker(vec![disk(3, 1, vec![chain(9, true, 9, 10)])]));
        let heads = head_chains(&status);
        let locs: Vec<ChainLoc> = heads.iter().map(|head| head.loc).collect();
        assert_eq!(
            locs,
            vec![
                ChainLoc {
                    gc_node_id: 10,
                    storage_node_id: 3,
                    disk_index: 1,
                    chain_id: 9,
                },
                ChainLoc {
                    gc_node_id: 20,
                    storage_node_id: 7,
                    disk_index: 0,
                    chain_id: 5,
                },
            ]
        );
    }

    #[test]
    fn summary_aggregates_local_head_chains() {
        let idle = chain(1, true, 10, 100);
        let mut busy = chain(2, true, 90, 100);
        busy.state = "MERGING".to_string();
        busy.scan_start_time = "2025-01-01 00:00:00".to_string();
        busy.evicted_size = 4096;
        let mut skeleton = chain(1, false, 0, 0);
        skeleton.scan_start_time = "1970-01-01 00:00:00.000".to_string();

        let mut status = HashMap::new();
        status.insert(7, worker(vec![disk(1, 0, vec![idle, skeleton])]));
        status.insert(3, worker(vec![disk(2, 0, vec![busy])]));

        let summary = to_value(gc_summary(&status)).unwrap();
        assert_eq!(summary["total_chains"], json!(2));
        assert_eq!(summary["chain_states"]["IDLE"], json!(1));
        assert_eq!(summary["chain_states"]["MERGING"], json!(1));
        assert_eq!(summary["max_usage"]["chain_id"], json!(2));
        assert_eq!(summary["max_usage"]["gc_node_id"], json!(3));
        assert!((summary["max_usage"]["usage_pct"].as_f64().unwrap() - 90.0).abs() < 1e-9);
        assert_eq!(summary["max_usage"]["total_size_bytes"], json!(90));
        // The epoch scan start of the skeleton / idle chain is not a candidate.
        assert_eq!(
            summary["oldest_scan"]["scan_start_time"],
            json!("2025-01-01 00:00:00")
        );
        assert_eq!(summary["max_eviction"]["chain_id"], json!(2));
        assert_eq!(summary["max_eviction"]["evicted_size_bytes"], json!(4096));
    }

    #[test]
    fn summary_has_no_extremes_when_only_unset_times() {
        let mut only_epoch = chain(1, true, 0, 100);
        only_epoch.scan_start_time = "1970-01-01 00:00:00.000".to_string();
        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![only_epoch])]));
        let summary = to_value(gc_summary(&status)).unwrap();
        assert_eq!(summary["oldest_scan"], Value::Null);
        assert_eq!(summary["max_eviction"], Value::Null);
        assert_eq!(summary["max_usage"]["chain_id"], json!(1));
    }

    #[test]
    fn table_summary_sums_and_merges_reuse_age() {
        let mut first = chain(1, true, 0, 100);
        first.table_stats = vec![
            table_stats("A", 10, 1000, "2025-01-01 00:00:00", dist(1.0, 2.0, 3.0)),
            table_stats("B", 1, 10, "1970-01-01 00:00:00.000", dist(0.0, 0.0, 0.0)),
        ];
        let mut second = chain(2, true, 0, 100);
        second.table_stats = vec![
            table_stats("A", 5, 500, "2025-06-01 00:00:00", dist(3.0, 4.0, 5.0)),
            table_stats("B", 2, 20, "2025-02-01 00:00:00", dist(0.0, 0.0, 0.0)),
        ];
        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![first, second])]));

        let rows = array_of(to_value(table_summary(&status)).unwrap());
        assert_eq!(rows.len(), 2);
        assert_eq!(rows[0]["table"], json!("A"));
        assert_eq!(rows[0]["total_blobs"], json!(15));
        assert_eq!(rows[0]["total_size_bytes"], json!(1500));
        assert_eq!(rows[0]["oldest_access_time"], json!("2025-06-01 00:00:00"));
        assert_eq!(rows[0]["oldest_access_chain_id"], json!(2));
        assert!(rows[0]["max_blob_age_days"].as_f64().unwrap() > 0.0);
        // Only distributions with max > 0 from both chains are merged.
        assert!((rows[0]["reuse_age"]["p50"].as_f64().unwrap() - 3.0).abs() < 1e-6);

        assert_eq!(rows[1]["table"], json!("B"));
        // The only real observations of B are zero distributions: max is 0.
        assert_eq!(rows[1]["oldest_access_time"], json!("2025-02-01 00:00:00"));
        assert_eq!(rows[1]["reuse_age"]["max"], json!(0.0));
    }

    #[test]
    fn table_summary_aggregates_access_count_and_weights_zero_ratio() {
        // Table A: chain 1 has an all-zero access-count distribution (never
        // accessed blobs) and chain 2 a nonzero one. Both are valid samples, so
        // p50 is the mean of both (2.0), not the mean of the nonzero one only (4.0).
        let mut first = chain(1, true, 0, 100);
        let mut a1 = table_stats("A", 10, 0, "", Distribution::default());
        a1.access_count_distribution = dist(0.0, 0.0, 0.0);
        a1.zero_access_count_ratio = 0.5;
        let mut b1 = table_stats("B", 0, 0, "", Distribution::default());
        b1.access_count_distribution = dist(0.0, 0.0, 0.0);
        b1.zero_access_count_ratio = 1.0;
        first.table_stats = vec![a1, b1];

        let mut second = chain(2, true, 0, 100);
        let mut a2 = table_stats("A", 30, 0, "", Distribution::default());
        a2.access_count_distribution = dist(2.0, 4.0, 8.0);
        a2.zero_access_count_ratio = 0.0;
        second.table_stats = vec![a2];

        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![first, second])]));

        let rows = array_of(to_value(table_summary(&status)).unwrap());
        assert_eq!(rows[0]["table"], json!("A"));
        assert_eq!(rows[0]["total_blobs"], json!(40));
        assert_eq!(rows[0]["access_count"]["p50"], json!(2.0));
        assert_eq!(rows[0]["access_count"]["max"], json!(8.0));
        // (0.5 * 10 + 0.0 * 30) / 40 = 0.125: weighted by the ratio's sample
        // count, not a plain per-chain mean (which would be 0.25). The fixture
        // helper defaults `access_count_samples` to `blob_count` here.
        let ratio = rows[0]["zero_access_count_ratio"].as_f64().unwrap();
        assert!((ratio - 0.125).abs() < 1e-6, "unexpected ratio {ratio}");

        // No scan samples: the weighted ratio is 0, not a division by zero.
        assert_eq!(rows[1]["table"], json!("B"));
        assert_eq!(rows[1]["total_blobs"], json!(0));
        assert_eq!(rows[1]["zero_access_count_ratio"], json!(0.0));
        assert_eq!(rows[1]["access_count"]["max"], json!(0.0));
    }

    #[test]
    fn table_summary_weights_zero_ratio_by_samples_not_retained_blobs() {
        // Chain 1 evicted most of its blobs: only 10 are retained, but its ratio
        // was computed over 1000 scanned samples. Chain 2 retains 30 blobs
        // (30 samples) with no zero-access blobs. Weighting by the retained
        // `blob_count` would give (0.5 * 10 + 0.0 * 30) / 40 = 0.125; the correct
        // sample-weighted value is (0.5 * 1000 + 0.0 * 30) / 1030 ≈ 0.4854.
        let mut first = chain(1, true, 0, 100);
        let mut a1 = table_stats("A", 10, 0, "", Distribution::default());
        a1.access_count_samples = 1000;
        a1.zero_access_count_ratio = 0.5;
        first.table_stats = vec![a1];

        let mut second = chain(2, true, 0, 100);
        let mut a2 = table_stats("A", 30, 0, "", Distribution::default());
        a2.access_count_samples = 30;
        a2.zero_access_count_ratio = 0.0;
        second.table_stats = vec![a2];

        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![first])]));
        status.insert(2, worker(vec![disk(2, 0, vec![second])]));

        let rows = array_of(to_value(table_summary(&status)).unwrap());
        // Total Blobs is the retained blob count and stays unaffected by the
        // ratio weighting.
        assert_eq!(rows[0]["total_blobs"], json!(40));
        let ratio = rows[0]["zero_access_count_ratio"].as_f64().unwrap();
        let expected = 500.0 / 1030.0;
        assert!(
            (ratio - expected).abs() < 1e-6,
            "sample-weighted ratio {ratio} != {expected}"
        );
        assert!(
            (ratio - 0.125).abs() > 0.3,
            "ratio {ratio} looks blob-count weighted"
        );

        // A blob with zero scan samples contributes no weight: the denominator
        // is the sample count, so the ratio is 0 even though blobs are retained.
        let mut only_retained = table_stats("A", 10, 0, "", Distribution::default());
        only_retained.access_count_samples = 0;
        only_retained.zero_access_count_ratio = 0.75;
        let mut only_chain = chain(1, true, 0, 100);
        only_chain.table_stats = vec![only_retained];
        let mut only_status = HashMap::new();
        only_status.insert(1, worker(vec![disk(1, 0, vec![only_chain])]));
        let rows = array_of(to_value(table_summary(&only_status)).unwrap());
        assert_eq!(rows[0]["total_blobs"], json!(10));
        assert_eq!(rows[0]["zero_access_count_ratio"], json!(0.0));
    }

    #[test]
    fn hotspot_roots_weight_zero_ratio_by_blob_count() {
        let mut first = chain(1, true, 0, 100);
        let mut stats_a = table_stats("A", 0, 0, "", Distribution::default());
        let mut h1 = hotspot("/r1", 10, 100, "user-1");
        h1.zero_access_count_ratio = 0.5;
        let mut h2 = hotspot("/r2", 5, 50, "");
        h2.zero_access_count_ratio = 1.0;
        stats_a.hotspots = vec![h1, h2];
        first.table_stats = vec![stats_a];

        let mut second = chain(2, true, 0, 100);
        let mut stats_a2 = table_stats("A", 0, 0, "", Distribution::default());
        let mut h3 = hotspot("/r1", 30, 1000, "user-2");
        h3.zero_access_count_ratio = 0.0;
        stats_a2.hotspots = vec![h3];
        second.table_stats = vec![stats_a2];

        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![first])]));
        status.insert(2, worker(vec![disk(2, 0, vec![second])]));

        let rows = array_of(to_value(hotspot_roots(&status)).unwrap());
        assert_eq!(rows[0]["root"], json!("/r1"));
        assert_eq!(rows[0]["blob_count"], json!(40));
        // (0.5 * 10 + 0.0 * 30) / 40 = 0.125 (a per-chain mean would be 0.25).
        let ratio = rows[0]["zero_access_count_ratio"].as_f64().unwrap();
        assert!((ratio - 0.125).abs() < 1e-6, "unexpected ratio {ratio}");
        // Single-chain hotspot: the ratio passes through unchanged.
        assert_eq!(rows[1]["root"], json!("/r2"));
        assert_eq!(rows[1]["zero_access_count_ratio"], json!(1.0));
    }

    #[test]
    fn hotspot_roots_merge_by_table_and_root_and_rank_by_size() {
        let mut first = chain(1, true, 0, 100);
        let mut stats_a = table_stats("A", 0, 0, "", Distribution::default());
        stats_a.hotspots = vec![hotspot("/r1", 10, 100, "user-1"), hotspot("/r2", 5, 50, "")];
        first.table_stats = vec![stats_a];
        let mut second = chain(2, true, 0, 100);
        let mut stats_a2 = table_stats("A", 0, 0, "", Distribution::default());
        stats_a2.hotspots = vec![hotspot("/r1", 4, 1000, "user-2"), hotspot("/r3", 1, 10, "")];
        second.table_stats = vec![stats_a2];
        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![first])]));
        status.insert(2, worker(vec![disk(2, 0, vec![second])]));

        let rows = array_of(to_value(hotspot_roots(&status)).unwrap());
        assert_eq!(rows.len(), 3);
        assert_eq!(rows[0]["root"], json!("/r1"));
        assert_eq!(rows[0]["rank"], json!(1));
        assert_eq!(rows[0]["blob_count"], json!(14));
        assert_eq!(rows[0]["total_size_bytes"], json!(1100));
        // First non-empty user in (gc_node_id, storage_node_id, disk_index) order.
        assert_eq!(rows[0]["user"], json!("user-1"));
        let chain_rows = rows[0]["chains"].as_array().unwrap();
        assert_eq!(chain_rows.len(), 2);
        assert_eq!(chain_rows[0]["chain_id"], json!(2));
        assert_eq!(chain_rows[0]["total_size_bytes"], json!(1000));
        assert_eq!(chain_rows[1]["chain_id"], json!(1));
        assert_eq!(rows[2]["root"], json!("/r3"));
    }

    #[test]
    fn hotspot_roots_are_capped_at_fifty() {
        let mut only = chain(1, true, 0, 100);
        let mut stats = table_stats("A", 0, 0, "", Distribution::default());
        stats.hotspots = (0..60)
            .map(|index| hotspot(&format!("/r{index:02}"), 1, index as u64 + 1, ""))
            .collect();
        only.table_stats = vec![stats];
        let mut status = HashMap::new();
        status.insert(1, worker(vec![disk(1, 0, vec![only])]));

        let rows = array_of(to_value(hotspot_roots(&status)).unwrap());
        assert_eq!(rows.len(), HOTSPOT_LIMIT);
        assert_eq!(rows[0]["root"], json!("/r59"));
        assert_eq!(rows[HOTSPOT_LIMIT - 1]["rank"], json!(50));
        assert_eq!(rows[HOTSPOT_LIMIT - 1]["root"], json!("/r10"));
    }

    #[test]
    fn active_and_error_rows_are_sorted_and_filtered() {
        let mut idle = chain(9, true, 0, 0);
        idle.state = "IDLE".to_string();
        let mut listing = chain(3, true, 10, 100);
        listing.state = "LISTING".to_string();
        listing.last_error = "boom".to_string();
        listing.last_error_time = "2026-01-01 00:00:00".to_string();
        let mut evicting = chain(1, true, 10, 100);
        evicting.state = "EVICTING".to_string();
        let non_head = chain(2, false, 0, 0);
        let mut status = HashMap::new();
        status.insert(
            4,
            worker(vec![disk(1, 0, vec![idle, listing, evicting, non_head])]),
        );

        let active = to_value(active_chain_rows(&status, None)).unwrap();
        let ids: Vec<u64> = active
            .as_array()
            .unwrap()
            .iter()
            .map(|row| row["chain_id"].as_u64().unwrap())
            .collect();
        assert_eq!(ids, vec![1, 3]);
        assert_eq!(active[1]["state"], json!("LISTING"));
        assert_eq!(active[1]["durations"]["merge_ms"], json!(0));

        let errors = array_of(to_value(chain_error_rows(&status, None)).unwrap());
        assert_eq!(errors.len(), 1);
        assert_eq!(errors[0]["chain_id"], json!(3));
        assert_eq!(errors[0]["error"], json!("boom"));
        assert_eq!(errors[0]["error_time"], json!("2026-01-01 00:00:00"));

        // Filtering by another GC worker returns nothing.
        assert!(active_chain_rows(&status, Some(5)).is_empty());
    }

    #[test]
    fn disk_row_has_derived_aggregates_and_top_chains() {
        let mut chains: Vec<GcChainSummary> = (1..=7)
            .map(|id| chain(id, true, u64::from(id) * 10, 100))
            .collect();
        chains[0].state = "LISTING".to_string();
        chains[1].state = "EVICTING".to_string();
        let disk = GcDiskStatus {
            node_id: 5,
            disk_index: 2,
            disk_path: "/data/disk2".to_string(),
            disk_capacity: 1000,
            disk_free: 250,
            total_chains: 7,
            local_head_chains: 7,
            ec_target_used_size: 12,
            last_update_time: "2026-01-02 03:04:05".to_string(),
            chains,
        };
        let row = to_value(gc_disk_row(&disk)).unwrap();
        assert_eq!(row["used_bytes"], json!(750));
        assert!((row["usage_pct"].as_f64().unwrap() - 75.0).abs() < 1e-9);
        assert_eq!(row["capacity_limit_bytes"], json!(700));
        assert_eq!(row["chain_states"]["LISTING"], json!(1));
        assert_eq!(row["chain_states"]["IDLE"], json!(5));
        assert_eq!(row["active_chains"], json!(2));
        assert_eq!(row["chain_count"], json!(7));
        let top = row["top_chains"].as_array().unwrap();
        assert_eq!(top.len(), DISK_TOP_CHAINS);
        assert_eq!(top[0]["chain_id"], json!(7));
        assert_eq!(top[4]["chain_id"], json!(3));
        assert_eq!(row["disk_path"], json!("/data/disk2"));
    }

    #[test]
    fn disk_chain_resolution_prefers_head_then_index_then_skeleton() {
        let mut index = HashMap::new();
        index.insert(42, chain(42, true, 999, 1000));
        let head = chain(42, true, 999, 1000);
        let non_head = chain(42, false, 0, 0);
        let orphan = chain(43, false, 0, 0);

        let (resolved, from) = resolve_disk_chain(&head, &index);
        assert_eq!(from, "disk");
        assert_eq!(resolved.total_size, 999);

        let (resolved, from) = resolve_disk_chain(&non_head, &index);
        assert_eq!(from, "index");
        assert_eq!(resolved.total_size, 999);

        let (resolved, from) = resolve_disk_chain(&orphan, &index);
        assert_eq!(from, "disk");
        assert_eq!(resolved.total_size, 0);
    }

    #[test]
    fn chain_resolution_follows_index_then_disk_fallbacks() {
        let disk_head = chain(5, true, 100, 200);
        let mut status = HashMap::new();
        status.insert(2, worker(vec![disk(1, 0, vec![disk_head])]));

        // Index entry that is a local head wins.
        let mut index = HashMap::new();
        index.insert(5, chain(5, true, 120, 200));
        let (resolved, from, head_location) = resolve_chain(&status, &index, 5).unwrap();
        assert_eq!(from, "index");
        assert_eq!(resolved.total_size, 120);
        assert_eq!(head_location.unwrap().gc_node_id, 2);

        // Non-head index entry: fall back to the local-head disk entry.
        index.insert(5, chain(5, false, 50, 200));
        let (resolved, from, _) = resolve_chain(&status, &index, 5).unwrap();
        assert_eq!(from, "disk");
        assert_eq!(resolved.total_size, 100);

        // Index entry without a disk head: the index entry is displayed.
        let empty_status = HashMap::new();
        let (resolved, from, head_location) = resolve_chain(&empty_status, &index, 5).unwrap();
        assert_eq!(from, "index");
        assert_eq!(resolved.total_size, 50);
        assert!(head_location.is_none());

        // No index entry: any disk entry is used.
        let no_index = HashMap::new();
        let (resolved, from, _) = resolve_chain(&status, &no_index, 5).unwrap();
        assert_eq!(from, "disk");
        assert_eq!(resolved.total_size, 100);

        assert!(resolve_chain(&status, &no_index, 777).is_none());
    }

    #[test]
    fn gc_worker_rows_are_sorted_and_count_failed_workers() {
        let mut info = RoutingInfo::default();
        info.nodes.insert(
            "9".to_string(),
            NodeInfo {
                node_type: NodeType::GcWorker,
                app: hf3fs_client::AppInfo {
                    hostname: "gc-9".to_string(),
                    ..Default::default()
                },
                ..Default::default()
            },
        );
        info.nodes.insert(
            "2".to_string(),
            NodeInfo {
                node_type: NodeType::GcWorker,
                app: hf3fs_client::AppInfo {
                    hostname: "gc-2".to_string(),
                    ..Default::default()
                },
                ..Default::default()
            },
        );
        // Not a GC worker: ignored.
        info.nodes.insert(
            "3".to_string(),
            NodeInfo {
                node_type: NodeType::Storage,
                ..Default::default()
            },
        );

        let mut status = HashMap::new();
        let mut gcs = worker(vec![disk(1, 0, vec![chain(1, true, 10, 100)])]);
        gcs.disks[0].disk_capacity = 1000;
        gcs.disks[0].disk_free = 400;
        status.insert(2, gcs);

        let (total, failed, rows) = gc_worker_rows(&info, &status);
        assert_eq!(total, 2);
        assert_eq!(failed, 1);
        let rows = array_of(to_value(rows).unwrap());
        let ids: Vec<u64> = rows
            .iter()
            .map(|row| row["node_id"].as_u64().unwrap())
            .collect();
        assert_eq!(ids, vec![2, 9]);
        assert_eq!(rows[0]["hostname"], json!("gc-2"));
        assert_eq!(rows[0]["disk_count"], json!(1));
        assert_eq!(rows[0]["total_chains"], json!(0));
        assert_eq!(rows[0]["capacity_bytes"], json!(1000));
        assert_eq!(rows[0]["free_bytes"], json!(400));
        assert_eq!(rows[0]["used_bytes"], json!(600));
        assert!((rows[0]["usage_pct"].as_f64().unwrap() - 60.0).abs() < 1e-9);
        assert_eq!(rows[0]["chain_states"]["IDLE"], json!(1));
        assert_eq!(rows[1]["disk_count"], json!(0));
        assert_eq!(rows[1]["fetched_at"], Value::Null);
    }

    #[test]
    fn disk_status_totals_are_saturating_and_startup_safe() {
        let gcs = worker(vec![
            GcDiskStatus {
                node_id: 1,
                disk_index: 0,
                disk_capacity: 100,
                disk_free: 40,
                total_chains: 3,
                local_head_chains: 2,
                chains: vec![chain(1, true, 0, 0), chain(2, true, 0, 0)],
                ..Default::default()
            },
            GcDiskStatus {
                node_id: 2,
                disk_index: 0,
                disk_capacity: 10,
                disk_free: 20,
                ..Default::default()
            },
        ]);
        let value = to_value(disk_status_card(&gcs)).unwrap();
        assert_eq!(value["disk_count"], json!(2));
        assert_eq!(value["total_chains"], json!(3));
        assert_eq!(value["local_head_chains"], json!(2));
        assert_eq!(value["capacity_bytes"], json!(110));
        assert_eq!(value["free_bytes"], json!(60));
        assert_eq!(value["used_bytes"], json!(50));
        assert_eq!(value["chain_states"]["IDLE"], json!(2));
        assert_eq!(value["fetched_at"], json!("2026-01-02 03:04:05"));
    }

    #[test]
    fn chain_detail_tables_and_hotspots_are_normalized() {
        let mut only = chain(8, true, 150, 300);
        let mut stats_a = table_stats("A", 10, 100, "1970-01-01 00:00:00.000", dist(1.0, 2.0, 3.0));
        let mut stats_b = table_stats("B", 5, 50, "2025-01-01 00:00:00", dist(0.0, 0.0, 0.0));
        stats_a.hotspots = vec![hotspot("/small", 1, 10, ""), hotspot("/big", 2, 90, "u")];
        stats_b.hotspots = vec![hotspot("/other", 1, 5, "")];
        only.table_stats = vec![stats_a, stats_b];

        let tables =
            array_of(to_value(table_stats_rows(&only.table_stats, only.capacity_limit)).unwrap());
        assert_eq!(tables.len(), 2);
        assert_eq!(tables[0]["table"], json!("A"));
        assert!((tables[0]["usage_pct"].as_f64().unwrap() - 100.0 / 3.0).abs() < 1e-6);
        assert_eq!(tables[0]["oldest_access_time"], Value::Null);
        assert_eq!(tables[0]["reuse_age"]["max"], json!(3.0));
        assert_eq!(tables[1]["table"], json!("B"));
        assert_eq!(
            tables[1]["oldest_access_time"],
            json!("2025-01-01 00:00:00")
        );

        let rows = array_of(to_value(chain_hotspot_rows(&only)).unwrap());
        let roots: Vec<&str> = rows
            .iter()
            .map(|row| row["root"].as_str().unwrap())
            .collect();
        assert_eq!(roots, vec!["/big", "/small", "/other"]);
        assert!((rows[0]["pct_of_table"].as_f64().unwrap() - 90.0).abs() < 1e-9);
        assert_eq!(rows[0]["user"], json!("u"));
        assert_eq!(rows[0]["age_distribution"]["p50"], json!(2.0));
    }

    #[test]
    fn chain_table_and_hotspot_rows_pass_through_access_count_fields() {
        let mut only = chain(8, true, 150, 300);
        let mut stats_a = table_stats("A", 10, 100, "", dist(1.0, 2.0, 3.0));
        stats_a.access_count_distribution = dist(0.0, 2.0, 9.0);
        stats_a.zero_access_count_ratio = 0.25;
        let mut h = hotspot("/root", 4, 90, "u");
        h.access_count_distribution = dist(0.0, 0.0, 0.0);
        h.zero_access_count_ratio = 0.75;
        stats_a.hotspots = vec![h];
        only.table_stats = vec![stats_a];

        let tables =
            array_of(to_value(table_stats_rows(&only.table_stats, only.capacity_limit)).unwrap());
        assert_eq!(tables[0]["access_count"]["p50"], json!(2.0));
        assert_eq!(tables[0]["access_count"]["max"], json!(9.0));
        assert_eq!(tables[0]["zero_access_count_ratio"], json!(0.25));

        // An all-zero access-count distribution is still reported (the table row
        // has scan samples) and the hotspot ratio passes through unchanged.
        let hotspots = array_of(to_value(chain_hotspot_rows(&only)).unwrap());
        assert_eq!(hotspots[0]["access_count_distribution"]["max"], json!(0.0));
        assert_eq!(hotspots[0]["zero_access_count_ratio"], json!(0.75));
    }

    #[test]
    fn openapi_document_registers_every_gc_path_and_typed_body() {
        let (_, document) = routes().split_for_parts();
        let json = to_value(&document).expect("document serializes");
        let schemas = &json["components"]["schemas"];
        for name in [
            "GcListResponse",
            "GcNodeDetailResponse",
            "GcDiskDetailResponse",
            "GcChainDetailResponse",
            "GcSummary",
            "GcTableSummaryRow",
            "GcTableStatsRow",
            "GcHotspotRootRow",
            "GcWorkerRow",
            "GcActiveChainRow",
            "GcResolvedChainRow",
            "GcChainSummaryModel",
            "GcChainHotspotRow",
            "GcDiskRow",
            "DistributionDto",
        ] {
            assert!(schemas[name].is_object(), "missing schema {name}");
        }

        let list_path = "/api/v1/clusters/{cluster}/gc";
        let disk_path =
            "/api/v1/clusters/{cluster}/gc/{gc_node_id}/disks/{storage_node_id}/{disk_index}";
        for path in [
            list_path,
            "/api/v1/clusters/{cluster}/gc/{gc_node_id}",
            disk_path,
            "/api/v1/clusters/{cluster}/gc-chains/{chain_id}",
        ] {
            let operation = &json["paths"][path]["get"];
            assert!(operation.is_object(), "missing path {path}");
            assert_eq!(operation["tags"][0], "GC");
        }
        assert_eq!(
            json["paths"][list_path]["get"]["responses"]["200"]["content"]["application/json"]
                ["schema"]["$ref"],
            "#/components/schemas/GcListResponse"
        );
        let params: Vec<&str> = json["paths"][disk_path]["get"]["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert_eq!(
            params,
            vec!["cluster", "gc_node_id", "storage_node_id", "disk_index"]
        );

        // JSON property names are snake_case and complete.
        assert_props(
            schemas,
            "GcListResponse",
            &[
                "meta",
                "workers",
                "summary",
                "table_summary",
                "hotspot_roots",
                "active_chains",
                "chain_errors",
                "gc_workers",
            ],
        );
        assert_props(
            schemas,
            "GcWorkerRow",
            &[
                "node_id",
                "hostname",
                "status",
                "config_version",
                "config_status",
                "disk_count",
                "total_chains",
                "chain_states",
                "capacity_bytes",
                "free_bytes",
                "used_bytes",
                "usage_pct",
                "fetched_at",
                "last_error",
            ],
        );
        assert_props(
            schemas,
            "GcResolvedChainRow",
            &[
                "chain_id",
                "is_local_head",
                "resolved_from",
                "state",
                "capacity_limit_bytes",
                "total_size_bytes",
                "usage_pct",
                "total_blobs",
                "scan_start_time",
                "table_stats",
                "durations",
                "last_gc_time",
                "evicted_blobs",
                "evicted_size_bytes",
                "skipped_blobs",
                "last_error",
                "last_error_time",
            ],
        );
        assert_props(
            schemas,
            "GcChainSummaryModel",
            &[
                "chain_id",
                "is_local_head",
                "state",
                "scan_start_time",
                "total_blobs",
                "total_size",
                "total_size_bytes",
                "capacity_limit",
                "last_list_duration_ms",
                "last_merge_duration_ms",
                "last_gc_start_time",
                "last_gc_duration_ms",
                "evicted_blobs",
                "evicted_size",
                "skipped_blobs",
                "last_gc_time",
                "last_error",
                "last_error_time",
                "delete_boost_active",
                "delete_boost_batch_size",
                "delete_boost_concurrency",
                "delete_boost_evict_size_limit",
                "delete_boost_max_batch_ratio",
                "usage_pct",
                "table_stats",
            ],
        );
        // The access-count additions are part of the public schema.
        assert_props(
            schemas,
            "GcTableSummaryRow",
            &[
                "table",
                "total_blobs",
                "total_size_bytes",
                "oldest_access_time",
                "newest_access_time",
                "max_blob_age_days",
                "oldest_access_chain_id",
                "reuse_age",
                "state_reuse_age",
                "access_count",
                "zero_access_count_ratio",
            ],
        );
        assert_props(
            schemas,
            "GcTableStatsRow",
            &[
                "table",
                "blob_count",
                "total_size_bytes",
                "usage_pct",
                "oldest_access_time",
                "newest_access_time",
                "reuse_age",
                "state_reuse_age",
                "access_count",
                "zero_access_count_ratio",
                "blob_count_by_size",
            ],
        );
        assert_props(
            schemas,
            "GcHotspotRootRow",
            &[
                "rank",
                "table",
                "root",
                "user",
                "blob_count",
                "total_size_bytes",
                "age_distribution",
                "access_count_distribution",
                "zero_access_count_ratio",
                "chains",
            ],
        );
        assert_props(
            schemas,
            "GcChainHotspotRow",
            &[
                "table",
                "root",
                "user",
                "blob_count",
                "total_size_bytes",
                "pct_of_table",
                "age_distribution",
                "access_count_distribution",
                "zero_access_count_ratio",
            ],
        );
        // Durations keep their phase names.
        assert_props(schemas, "GcDurations", &["list_ms", "merge_ms", "gc_ms"]);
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
        .routes(routes!(list))
        .routes(routes!(node_detail))
        .routes(routes!(disk_detail))
        .routes(routes!(chain_detail))
}
