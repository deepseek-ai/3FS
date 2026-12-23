//! Global (non cluster-scoped) API handlers: health, cluster overview list,
//! cluster detail, routing info and disk alerts.

use std::collections::{BTreeMap, HashMap};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{NodeStatus, NodeType, PublicTargetState, ReleaseVersion, RoutingInfo};
use serde::Serialize;
use serde_json::Value;
use utoipa::ToSchema;

use crate::context::WrappedState;
use crate::state::{summarize_disk_errors, CachedClusterData, ClusterInfo};

use super::dto;
use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{json_ok, load_cluster, routing_info as routing_info_of, ApiError, ApiResult};

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// Liveness and authentication mode of this deployment.
#[derive(Debug, Serialize, ToSchema)]
pub struct HealthResponse {
    /// Always `"ok"` when the server responds.
    pub status: String,
    /// WebUI build version.
    pub version: String,
    /// Server local time (no timezone).
    pub generated_at: String,
    pub auth: AuthMode,
    /// Number of clusters configured in `config.toml`.
    pub cluster_count: usize,
}

/// Authentication mechanisms enabled for this deployment.
#[derive(Debug, Serialize, ToSchema)]
pub struct AuthMode {
    /// Logto/OIDC SSO gate enabled.
    pub sso_enabled: bool,
    /// `Authorization: Bearer` access tokens accepted.
    pub bearer_enabled: bool,
}

/// Dashboard-style summary of one cluster.
#[derive(Debug, Serialize, ToSchema)]
pub struct ClusterOverview {
    pub cluster: String,
    pub is_test: bool,
    /// Routing-freshness information; `null` until the first refresh succeeds.
    pub routing: Option<super::schemas::RoutingStatus>,
    pub nodes: NodeCounts,
    pub chains: ChainCounts,
    pub targets: TargetCounts,
    pub storage: StorageSummary,
    pub disk_errors: DiskErrorCounts,
}

/// Node counts of a cluster.
#[derive(Debug, Serialize, ToSchema)]
pub struct NodeCounts {
    pub total: usize,
    /// Count per node status wire string (healthy and abnormal states alike).
    pub status_counts: BTreeMap<String, usize>,
    /// Number of nodes not in `PRIMARY_MGMTD` / `HEARTBEAT_CONNECTED`.
    pub abnormal: usize,
    /// Number of nodes in the derived `CRITICAL` resource state (a disk carries
    /// a critical target).
    pub critical: usize,
    /// Number of nodes whose derived local status is `SYNCING` (a target on the
    /// node is syncing); critical nodes are counted under `critical` only.
    pub syncing: usize,
}

/// Chain counts of a cluster, derived like the Chains page.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainCounts {
    pub total: usize,
    /// Count per derived chain status (`SERVING`, `SYNCING`, `UNAVAILABLE`,
    /// `PARTIAL`, `CRITICAL` or `UNSERVICEABLE`).
    pub status_counts: BTreeMap<String, usize>,
    /// Number of chains not `SERVING`.
    pub abnormal: usize,
}

/// Target counts of a cluster.
#[derive(Debug, Serialize, ToSchema)]
pub struct TargetCounts {
    pub total: usize,
    /// Count per target public state wire string.
    pub public_state_counts: BTreeMap<String, usize>,
    /// Number of targets not `SERVING`.
    pub abnormal: usize,
}

/// Reported storage capacity and usage of a cluster.
#[derive(Debug, Serialize, ToSchema)]
pub struct StorageSummary {
    /// Number of visible storage nodes.
    pub node_count: usize,
    /// Sum of the capacities reported by the cached `spaceInfo` samples.
    pub total_capacity_bytes: u64,
    /// Sum of the free bytes reported by the cached `spaceInfo` samples.
    pub total_free_bytes: u64,
    /// Sum of target `usedSize` (mgmtd-reported, same as the dashboard).
    pub total_used_bytes: u64,
    /// `totalUsedBytes / totalCapacityBytes` in `0..=100` (0 when no capacity).
    pub usage_pct: f64,
    /// Newest storage release version; `null` when no storage node is known.
    pub storage_version: Option<StorageVersionSummary>,
}

/// Newest storage release version and how many storage nodes run it.
#[derive(Debug, Serialize, ToSchema)]
pub struct StorageVersionSummary {
    /// Release version formatted like the Nodes page shows it.
    pub version: String,
    /// Number of storage nodes.
    pub node_count: usize,
    /// Number of storage nodes running exactly `version`.
    pub latest_node_count: usize,
}

/// I/O-failure coverage over cached chunk-engine reports.
#[derive(Debug, Serialize, ToSchema)]
pub struct DiskErrorCounts {
    pub failed_disks: usize,
    pub reported_disks: usize,
    pub current_nodes: usize,
    pub stale_nodes: usize,
    pub unavailable_nodes: usize,
}

/// `GET /api/v1/clusters` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ClusterListResponse {
    pub generated_at: String,
    pub total: usize,
    pub items: Vec<ClusterOverview>,
}

/// `GET /api/v1/clusters/{cluster}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ClusterDetailResponse {
    pub meta: Meta,
    pub overview: ClusterOverview,
}

/// `GET /api/v1/clusters/{cluster}/routing-info` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct RoutingInfoResponse {
    pub meta: Meta,
    /// Raw mgmtd `RoutingInfo` wire payload (camelCase maps keyed by id strings).
    #[schema(value_type = Object)]
    pub routing_info: Value,
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/health` — liveness plus the authentication modes enabled for
/// this deployment. Never exposes secrets.
#[utoipa::path(
    get,
    path = "/api/v1/health",
    tag = "Global",
    summary = "Liveness and authentication mode",
    description = "Returns the WebUI version and whether SSO / Bearer authentication are enabled. Never exposes secrets.",
    responses(
        (status = 200, description = "Health document.", body = HealthResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
    )
)]
pub async fn health(State(state): State<Arc<WrappedState>>) -> ApiResult {
    let cluster_count = state.app.list_clusters().await.len();
    Ok(json_ok(HealthResponse {
        status: "ok".to_string(),
        version: env!("CARGO_PKG_VERSION").to_string(),
        generated_at: super::now_string(),
        auth: AuthMode {
            sso_enabled: state.app.sso.enabled(),
            bearer_enabled: state.app.sso.bearer_enabled(),
        },
        cluster_count,
    }))
}

/// `GET /api/v1/clusters` — one dashboard-style summary per configured
/// cluster, in `config.toml` order.
#[utoipa::path(
    get,
    path = "/api/v1/clusters",
    tag = "Global",
    summary = "List clusters with dashboard summaries",
    description = "One summary per configured cluster in config.toml order: entity counts, abnormal-state counts, reported storage capacity/usage, disk-error coverage and the newest storage release version. Mirrors the Dashboard page.",
    params(
        ("is_test" = Option<bool>, Query, description = "Filter to test (true) or prod (false) clusters; omit for all."),
    ),
    responses(
        (status = 200, description = "Cluster summaries.", body = ClusterListResponse),
        (status = 400, description = "Invalid is_test value.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
    )
)]
pub async fn clusters(
    State(state): State<Arc<WrappedState>>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let is_test_filter = match query.get("is_test").map(String::as_str) {
        None | Some("") => None,
        Some(v) if matches!(v, "1" | "true" | "TRUE" | "yes") => Some(true),
        Some(v) if matches!(v, "0" | "false" | "FALSE" | "no") => Some(false),
        Some(v) => {
            return Err(ApiError::bad_request(format!(
                "invalid is_test '{v}'; expected true or false"
            )))
        }
    };

    let clusters = state.app.list_clusters().await;
    let items: Vec<ClusterOverview> = {
        let cache = state.app.caches.read().await;
        clusters
            .iter()
            .filter(|c| is_test_filter.map(|t| c.is_test == t).unwrap_or(true))
            .map(|c| cluster_overview(c, cache.get(&c.name)))
            .collect()
    };
    Ok(json_ok(ClusterListResponse {
        generated_at: super::now_string(),
        total: items.len(),
        items,
    }))
}

/// `GET /api/v1/clusters/{cluster}` — the same summary as one list item.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}",
    tag = "Global",
    summary = "One cluster summary",
    description = "Same summary as a /api/v1/clusters item, wrapped with the routing-freshness envelope.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
    ),
    responses(
        (status = 200, description = "Cluster summary and metadata.", body = ClusterDetailResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
    )
)]
pub async fn cluster_detail(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
) -> ApiResult {
    let cluster = load_cluster(&state, &cluster_name).await?;
    let (overview, meta) = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        (cluster_overview(&cluster, entry), meta_of(&cluster, entry))
    };
    Ok(json_ok(ClusterDetailResponse { meta, overview }))
}

/// `GET /api/v1/clusters/{cluster}/routing-info` — the complete cached
/// routing-info snapshot in mgmtd wire format.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/routing-info",
    tag = "Routing info",
    summary = "Complete cached routing-info snapshot",
    description = "The raw mgmtd getRoutingInfo payload in wire format (camelCase, maps keyed by decimal id strings): routingInfoVersion, bootstrapping, nodes, chainTables, chains, targets and crEcMappings. Cluster filters are already applied. Use this endpoint for fields the dedicated endpoints do not expose; the machine-readable shape is described by the mgmtd RoutingInfo schema rather than the WebUI models.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("sections" = Option<String>, Query, description = "Comma-separated subset of `nodes,chain_tables,chains,targets,cr_ec_mappings` to include. Omit for all sections (very large clusters can return hundreds of MB; prefer the dedicated endpoints)."),
    ),
    responses(
        (status = 200, description = "Routing info snapshot and metadata.", body = RoutingInfoResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn routing_info(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let sections = parse_sections(query.get("sections").map(String::as_str))?;
    super::cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info_of(entry)?;
        let raw = routing_info_sections(info, &sections)
            .map_err(|e| ApiError::internal(format!("failed to serialize routing info: {e}")))?;
        Ok(RoutingInfoResponse {
            meta,
            routing_info: raw,
        })
    })
    .await
}

/// Sections of the raw routing-info payload that can be requested individually.
const ROUTING_INFO_SECTIONS: [&str; 5] = [
    "nodes",
    "chain_tables",
    "chains",
    "targets",
    "cr_ec_mappings",
];

/// Parse the optional `sections` query parameter (comma separated, snake_case
/// names). `None` means every section.
fn parse_sections(raw: Option<&str>) -> Result<Option<Vec<&'static str>>, ApiError> {
    let Some(raw) = raw.map(str::trim).filter(|raw| !raw.is_empty()) else {
        return Ok(None);
    };
    let mut selected = Vec::new();
    for name in raw.split(',') {
        let name = name.trim();
        if name.is_empty() {
            continue;
        }
        let section = ROUTING_INFO_SECTIONS
            .iter()
            .find(|section| **section == name)
            .ok_or_else(|| {
                ApiError::bad_request(format!(
                    "invalid routing-info section '{name}'; allowed values: {}",
                    ROUTING_INFO_SECTIONS.join(", ")
                ))
            })?;
        if !selected.contains(section) {
            selected.push(*section);
        }
    }
    Ok(Some(selected))
}

/// Serialize the requested routing-info sections into one object. The version
/// and bootstrapping flag are always included.
fn routing_info_sections(
    info: &RoutingInfo,
    sections: &Option<Vec<&'static str>>,
) -> Result<Value, serde_json::Error> {
    let include = |name: &str| sections.as_ref().is_none_or(|list| list.contains(&name));
    let mut object = serde_json::Map::new();
    object.insert(
        "routingInfoVersion".to_string(),
        serde_json::json!(info.routing_info_version),
    );
    object.insert(
        "bootstrapping".to_string(),
        serde_json::json!(info.bootstrapping),
    );
    if include("nodes") {
        object.insert("nodes".to_string(), serde_json::to_value(&info.nodes)?);
    }
    if include("chain_tables") {
        object.insert(
            "chainTables".to_string(),
            serde_json::to_value(&info.chain_tables)?,
        );
    }
    if include("chains") {
        object.insert("chains".to_string(), serde_json::to_value(&info.chains)?);
    }
    if include("targets") {
        object.insert("targets".to_string(), serde_json::to_value(&info.targets)?);
    }
    if include("cr_ec_mappings") {
        object.insert(
            "crEcMappings".to_string(),
            serde_json::to_value(&info.cr_ec_mappings)?,
        );
    }
    Ok(Value::Object(object))
}

/// `GET /api/v1/disk-alerts` — the same journal as the existing
/// `/api/disk-alerts` endpoint (which the UI polls every 5s).
#[utoipa::path(
    get,
    path = "/api/v1/disk-alerts",
    tag = "Global",
    summary = "Disk-failure alert journal",
    description = "Polling endpoint for the Prod disk-failure journal (same data the UI polls every 5s). Pass the returned instance and cursor to fetch events incrementally. Event objects are the legacy snake_case disk-alert records.",
    params(
        ("instance" = Option<String>, Query, description = "Journal instance returned by the previous poll."),
        ("after" = Option<u64>, Query, description = "Cursor returned by the previous poll."),
    ),
    responses(
        (status = 200, description = "Alert journal page.", body = serde_json::Value),
        (status = 400, description = "Invalid cursor.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
    )
)]
pub async fn disk_alerts(
    State(state): State<Arc<WrappedState>>,
    Query(params): Query<HashMap<String, String>>,
) -> ApiResult {
    let instance = params.get("instance").map(String::as_str);
    let after = match params.get("after").map(String::as_str) {
        Some(v) if !v.is_empty() => Some(
            v.parse::<u64>()
                .map_err(|_| ApiError::bad_request(format!("invalid after '{v}'")))?,
        ),
        _ => None,
    };
    let response = state.app.get_disk_alerts(instance, after).await;
    Ok(json_ok(response))
}

// ---------------------------------------------------------------------------
// Dashboard-style per-cluster summary
// ---------------------------------------------------------------------------

/// Build one [`ClusterOverview`] (dashboard row) from the cached state.
///
/// Shared with [`super::metrics`] so the Prometheus exposition uses the same
/// counts as `GET /api/v1/clusters` and never issues live mgmtd RPCs.
pub(crate) fn cluster_overview(
    cluster: &ClusterInfo,
    entry: Option<&CachedClusterData>,
) -> ClusterOverview {
    let Some(entry) = entry else {
        return empty_overview(cluster);
    };
    let Some(info) = entry.info.as_ref() else {
        return empty_overview(cluster);
    };

    let mut node_states: BTreeMap<String, usize> = BTreeMap::new();
    for node in info.nodes.values() {
        *node_states
            .entry(crate::components::node_status_str(&node.status).to_string())
            .or_default() += 1;
    }
    let node_abnormal = info
        .nodes
        .values()
        .filter(|n| {
            !matches!(
                n.status,
                NodeStatus::PrimaryMgmtd | NodeStatus::HeartbeatConnected
            )
        })
        .count();

    let Some(health) = entry.chain_health() else {
        return empty_overview(cluster);
    };
    let mut chain_states: BTreeMap<String, usize> = BTreeMap::new();
    for chain in info.chains.values() {
        *chain_states
            .entry(health.status(chain).to_string())
            .or_default() += 1;
    }
    let chain_abnormal = chain_states
        .iter()
        .filter(|(state, _)| state.as_str() != "SERVING")
        .map(|(_, count)| *count)
        .sum::<usize>();

    let mut target_states: BTreeMap<String, usize> = BTreeMap::new();
    let mut target_used: u64 = 0;
    for target in info.targets.values() {
        target_used = target_used.saturating_add(target.used_size);
        *target_states
            .entry(crate::components::public_state_str(&target.public_state).to_string())
            .or_default() += 1;
    }
    let target_abnormal = info
        .targets
        .values()
        .filter(|t| t.public_state != PublicTargetState::Serving)
        .count();

    // Storage capacity comes from the cached per-node `spaceInfo` samples.
    let mut storage_nodes = 0usize;
    let mut total_capacity: u64 = 0;
    let mut total_free: u64 = 0;
    for (node_id, node) in &info.nodes {
        if node.node_type != NodeType::Storage {
            continue;
        }
        storage_nodes += 1;
        if let Some(space) = node_id
            .parse::<u32>()
            .ok()
            .and_then(|id| entry.space_info.get(&id))
        {
            for disk in &space.disks {
                total_capacity = total_capacity.saturating_add(disk.capacity);
                total_free = total_free.saturating_add(disk.free);
            }
        }
    }

    let disk_errors = summarize_disk_errors(info, &entry.chunk_engine_usage);
    ClusterOverview {
        cluster: cluster.name.clone(),
        is_test: cluster.is_test,
        routing: Some(meta_of(cluster, Some(entry)).routing.unwrap_or_else(|| {
            super::schemas::RoutingStatus {
                version: 0,
                version_since: String::new(),
                last_success_at: String::new(),
                last_attempt_at: String::new(),
                last_error: None,
                stale: true,
                age_seconds: None,
                available: false,
                bootstrapping: false,
            }
        })),
        nodes: NodeCounts {
            total: info.nodes.len(),
            status_counts: node_states,
            abnormal: node_abnormal,
            critical: health.critical_node_count(),
            syncing: health.syncing_node_count(),
        },
        chains: ChainCounts {
            total: info.chains.len(),
            status_counts: chain_states,
            abnormal: chain_abnormal,
        },
        targets: TargetCounts {
            total: info.targets.len(),
            public_state_counts: target_states,
            abnormal: target_abnormal,
        },
        storage: StorageSummary {
            node_count: storage_nodes,
            total_capacity_bytes: total_capacity,
            total_free_bytes: total_free,
            total_used_bytes: target_used,
            usage_pct: dto::usage_pct(target_used, total_capacity),
            storage_version: storage_version(info),
        },
        disk_errors: DiskErrorCounts {
            failed_disks: disk_errors.failed_disks,
            reported_disks: disk_errors.reported_disks,
            current_nodes: disk_errors.current_nodes,
            stale_nodes: disk_errors.stale_nodes,
            unavailable_nodes: disk_errors.unavailable_nodes,
        },
    }
}

fn empty_overview(cluster: &ClusterInfo) -> ClusterOverview {
    ClusterOverview {
        cluster: cluster.name.clone(),
        is_test: cluster.is_test,
        routing: None,
        nodes: NodeCounts {
            total: 0,
            status_counts: BTreeMap::new(),
            abnormal: 0,
            critical: 0,
            syncing: 0,
        },
        chains: ChainCounts {
            total: 0,
            status_counts: BTreeMap::new(),
            abnormal: 0,
        },
        targets: TargetCounts {
            total: 0,
            public_state_counts: BTreeMap::new(),
            abnormal: 0,
        },
        storage: StorageSummary {
            node_count: 0,
            total_capacity_bytes: 0,
            total_free_bytes: 0,
            total_used_bytes: 0,
            usage_pct: 0.0,
            storage_version: None,
        },
        disk_errors: DiskErrorCounts {
            failed_disks: 0,
            reported_disks: 0,
            current_nodes: 0,
            stale_nodes: 0,
            unavailable_nodes: 0,
        },
    }
}

/// Newest storage release version and how many storage nodes run it — the
/// dashboard's `Storage Version` column.
fn storage_version(info: &RoutingInfo) -> Option<StorageVersionSummary> {
    let versions: Vec<&ReleaseVersion> = info
        .nodes
        .values()
        .filter(|node| node.node_type == NodeType::Storage)
        .map(|node| &node.app.release_version)
        .collect();
    let latest = versions
        .iter()
        .copied()
        .max_by_key(|v| storage_version_key(v))?;
    let display = crate::components::format_release_version(latest);
    let node_count = versions.len();
    let latest_node_count = versions
        .iter()
        .filter(|v| crate::components::format_release_version(v) == display)
        .count();
    Some(StorageVersionSummary {
        version: display,
        node_count,
        latest_node_count,
    })
}

/// Ordering key following `ReleaseVersion::operator<=>` in C++.
fn storage_version_key(v: &ReleaseVersion) -> (u8, u64, u64, u64, u64, u32) {
    if v.major_version == 1 {
        (
            v.major_version,
            v.build_time_in_seconds >> 32,
            u64::from(v.minor_version == 0),
            v.build_time_in_seconds & 0xffff_ffff,
            u64::from(v.build_pipeline_id),
            v.commit_hash_short,
        )
    } else {
        (
            v.major_version,
            u64::from(v.minor_version),
            u64::from(v.patch_version),
            u64::from(v.build_pipeline_id),
            v.build_time_in_seconds,
            v.commit_hash_short,
        )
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
        .routes(routes!(health))
        .routes(routes!(clusters))
        .routes(routes!(cluster_detail))
        .routes(routes!(disk_alerts))
        .routes(routes!(routing_info))
}
