//! Nodes API: cluster node list and node detail.
//!
//! Every field comes from the cached routing-info snapshot (`/nodes` and the
//! Nodes detail page data sources). Detail additionally embeds the cached
//! `space_info` / `chunk_engine_usage` samples for STORAGE nodes and the cached
//! `getDiskStatus` snapshot for GC_WORKER nodes, i.e. exactly the extra cards
//! the Nodes detail page shows.

use std::collections::HashMap;
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{GcDiskStatus, NodeInfo, NodeStatus, NodeType, RoutingInfo};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::state::GcNodeDiskStatus;

use super::dto::{self, NodeDto};
use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{
    cluster_scope, matches_ci, paginate, paging, path_id, query_text, routing_info, ApiError,
    ApiResult,
};

/// Node types in the Configs page's fixed order (the order the Configs list
/// uses for its rows). Kept here because it is also the canonical list of
/// accepted `type` filter values.
pub(crate) const NODE_TYPE_ORDER: [NodeType; 10] = [
    NodeType::Mgmtd,
    NodeType::Meta,
    NodeType::Storage,
    NodeType::Client,
    NodeType::Fuse,
    NodeType::EcWorker,
    NodeType::GcWorker,
    NodeType::KvCache,
    NodeType::VeCache,
    NodeType::MetaCacheDirectory,
];

/// Node status wire strings in enum order.
pub(crate) const NODE_STATUS_VALUES: [&str; 5] = [
    "PRIMARY_MGMTD",
    "HEARTBEAT_CONNECTED",
    "HEARTBEAT_CONNECTING",
    "HEARTBEAT_FAILED",
    "DISABLED",
];

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/nodes` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct NodeListResponse {
    pub meta: Meta,
    /// Number of nodes matching the filters (before paging).
    pub total: usize,
    /// Offset of the first returned node.
    pub offset: usize,
    /// Effective page size after clamping to `1..=2000`.
    pub limit: usize,
    pub items: Vec<NodeDto>,
}

/// `GET /api/v1/clusters/{cluster}/nodes/{node_id}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct NodeDetailResponse {
    pub meta: Meta,
    pub node: NodeDto,
    /// Storage-specific block (same shape as the storages node detail) for
    /// `STORAGE` nodes; `null` for every other node type.
    pub storage: Option<super::storages::StorageDetailBlock>,
    /// Minimal GC-worker summary for `GC_WORKER` nodes; `null` for every other
    /// node type or when no `getDiskStatus` snapshot is cached yet.
    pub gc: Option<GcWorkerSummary>,
}

/// Minimal GC-worker disk-status card of the node detail.
///
/// This deliberately duplicates a small part of the GC module instead of
/// depending on it: the node detail page only needs the Disk Status card totals
/// and one row per disk; the complete GC view lives in `api/gc.rs`.
#[derive(Debug, Serialize, ToSchema)]
pub struct GcWorkerSummary {
    pub disks: Vec<GcWorkerDiskRow>,
    /// Time of the last successful `getDiskStatus` poll.
    pub fetched_at: String,
    /// Error of the most recent failed poll, cleared on success.
    pub last_error: Option<String>,
    /// Sum of the disks' capacities.
    pub total_capacity_bytes: u64,
    /// Sum of the disks' free bytes.
    pub total_free_bytes: u64,
    /// `total_capacity_bytes - total_free_bytes` (saturating).
    pub total_used_bytes: u64,
    /// `total_used_bytes / total_capacity_bytes` in `0..=100` (0 without
    /// capacity).
    pub usage_pct: f64,
    /// Sum of `total_chains` over the disks (non-head chains included).
    pub total_chains: u64,
}

/// One disk of a GC worker's disk-status card.
#[derive(Debug, Serialize, ToSchema)]
pub struct GcWorkerDiskRow {
    /// Node id the disk belongs to.
    pub storage_node_id: u32,
    pub disk_index: u32,
    pub disk_path: String,
    pub capacity_bytes: u64,
    pub free_bytes: u64,
    /// `capacity_bytes - free_bytes` (saturating).
    pub used_bytes: u64,
    /// `used_bytes / capacity_bytes` in `0..=100` (0 without capacity).
    pub usage_pct: f64,
    pub total_chains: u32,
    pub local_head_chains: u32,
    /// Sum of `used_size` for all EC targets on this disk.
    pub ec_target_used_size_bytes: u64,
    pub last_update_time: String,
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// Display names of every node type, in [`NODE_TYPE_ORDER`].
pub(crate) fn node_type_names() -> Vec<&'static str> {
    NODE_TYPE_ORDER
        .iter()
        .map(components::node_type_str)
        .collect()
}

/// Parse a node-type filter/path segment; unknown values are `400` listing the
/// accepted values.
pub(crate) fn parse_node_type_arg(raw: &str) -> Result<NodeType, ApiError> {
    components::parse_node_type(raw).ok_or_else(|| {
        ApiError::bad_request(format!(
            "invalid node type '{raw}'; expected one of {}",
            node_type_names().join(", ")
        ))
    })
}

/// Parse a node-status filter; unknown values are `400` listing the accepted
/// values. The match is exact (wire string), like the page's enum filters.
fn parse_node_status_arg(raw: &str) -> Result<NodeStatus, ApiError> {
    let status = match raw {
        "PRIMARY_MGMTD" => NodeStatus::PrimaryMgmtd,
        "HEARTBEAT_CONNECTED" => NodeStatus::HeartbeatConnected,
        "HEARTBEAT_CONNECTING" => NodeStatus::HeartbeatConnecting,
        "HEARTBEAT_FAILED" => NodeStatus::HeartbeatFailed,
        "DISABLED" => NodeStatus::Disabled,
        _ => {
            return Err(ApiError::bad_request(format!(
                "invalid status '{raw}'; expected one of {}",
                NODE_STATUS_VALUES.join(", ")
            )))
        }
    };
    Ok(status)
}

/// Cached nodes with their numeric id, deterministically ordered.
///
/// Ordering: numeric node id ascending; routing-info keys that are not decimal
/// integers collapse to id `0` exactly like the pages, and those ties are
/// broken by the raw map key so the output is deterministic.
fn sorted_nodes(info: &RoutingInfo) -> Vec<(u32, &NodeInfo)> {
    let mut nodes: Vec<(u32, &str, &NodeInfo)> = info
        .nodes
        .iter()
        .map(|(key, node)| (dto::parse_node_id(key), key.as_str(), node))
        .collect();
    nodes.sort_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.cmp(b.1)));
    nodes.into_iter().map(|(id, _, node)| (id, node)).collect()
}

/// `GET /api/v1/clusters/{cluster}/nodes`
///
/// Sorted by numeric node id ascending (see [`sorted_nodes`]).
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/nodes",
    tag = "Nodes",
    summary = "List nodes of a cluster",
    description = "One row per node of the cached routing info, sorted by numeric node id ascending (routing-info keys that are not decimal integers collapse to id 0 and are tie-broken by the raw key). The filters narrow the row set and `total` counts the matching nodes before paging. Rows are paginated server-side; no live mgmtd RPC is issued.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("type" = Option<String>, Query, description = "Only nodes of this type, exact and case-sensitive: `MGMTD`, `META`, `STORAGE`, `CLIENT`, `FUSE`, `EC_WORKER`, `GC_WORKER`, `KVCACHE`, `VECACHE` or `META_CACHE_DIRECTORY`."),
        ("status" = Option<String>, Query, description = "Only nodes in this status, exact and case-sensitive: `PRIMARY_MGMTD`, `HEARTBEAT_CONNECTED`, `HEARTBEAT_CONNECTING`, `HEARTBEAT_FAILED` or `DISABLED`."),
        ("hostname" = Option<String>, Query, description = "Case-insensitive substring match on the hostname."),
        ("offset" = Option<usize>, Query, description = "Rows to skip (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "Paginated node rows.", body = NodeListResponse),
        (status = 400, description = "Invalid node type, status or paging parameter.", body = ErrorBody),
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
    let paging = paging(&query)?;
    let filter_type = match query_text(&query, "type") {
        Some(raw) => Some(parse_node_type_arg(raw)?),
        None => None,
    };
    let filter_status = match query_text(&query, "status") {
        Some(raw) => Some(parse_node_status_arg(raw)?),
        None => None,
    };
    let filter_hostname = query_text(&query, "hostname");

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let health = super::chain_health(entry)?;

        // Filter and page over cheap `(id, &NodeInfo)` refs (already sorted by
        // `sorted_nodes`); build the `NodeDto` rows only for the requested page.
        let rows: Vec<(u32, &NodeInfo)> = sorted_nodes(info)
            .into_iter()
            .filter(|(_, node)| {
                filter_type.is_none_or(|t| node.node_type == t)
                    && filter_status.is_none_or(|s| node.status == s)
                    && filter_hostname.is_none_or(|h| matches_ci(&node.app.hostname, h))
            })
            .collect();
        let (total, page) = paginate(rows, paging);
        let items: Vec<NodeDto> = page
            .into_iter()
            .map(|(node_id, node)| dto::node_dto(node_id, node, health))
            .collect();
        Ok(NodeListResponse {
            meta,
            total,
            offset: paging.offset,
            limit: paging.limit,
            items,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/nodes/{node_id}`
///
/// `node_id` must be numeric (`400`) and present in routing info (`404`).
/// On top of the node row it embeds:
/// - `storage`: the same object as `GET .../storages/{node_id}` for STORAGE
///   nodes, `null` for every other type;
/// - `gc`: a minimal GC-worker summary for GC_WORKER nodes, `null` for every
///   other type or when no `getDiskStatus` snapshot is cached yet (the full
///   detail is `GET .../gc/{gc_node_id}`).
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/nodes/{node_id}",
    tag = "Nodes",
    summary = "One node, with storage or GC detail cards",
    description = "Node row from the cached routing info. For STORAGE nodes `storage` embeds the same block as `GET /api/v1/clusters/{cluster}/storages/{node_id}` (space, chunk-engine and chunk-space samples); for GC_WORKER nodes `gc` embeds the minimal disk-status card of the cached `getDiskStatus` snapshot. The other card is `null`; `gc` is also `null` when no snapshot has been cached yet. No live RPC is issued.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("node_id" = u32, Path, description = "Numeric node id (non-numeric is 400)."),
    ),
    responses(
        (status = 200, description = "Node row with its detail cards.", body = NodeDetailResponse),
        (status = 400, description = "Node id is not a number.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or node not in routing info.", body = ErrorBody),
        (status = 503, description = "Routing info or the cluster cache is not available yet.", body = ErrorBody),
    )
)]
pub async fn detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, raw_node_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let node_id: u32 = path_id(&raw_node_id, "node id")?;
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let cached =
            entry.ok_or_else(|| ApiError::unavailable("cluster cache is not available yet"))?;
        let health = super::chain_health(entry)?;

        // Canonical decimal key: routing-info node map keys are decimal ids.
        let Some(node) = info.nodes.get(&node_id.to_string()) else {
            return Err(ApiError::not_found(format!(
                "node {node_id} not found in routing info"
            )));
        };

        let storage = if node.node_type == NodeType::Storage {
            Some(super::storages::storage_detail_block(
                &cached.space_info,
                &cached.chunk_engine_usage,
                health,
                node_id,
            ))
        } else {
            None
        };
        let gc = if node.node_type == NodeType::GcWorker {
            gc_worker_summary(cached.gc_disk_status.get(&node_id))
        } else {
            None
        };

        Ok(NodeDetailResponse {
            meta,
            node: dto::node_dto(node_id, node, health),
            storage,
            gc,
        })
    })
    .await
}

// ---------------------------------------------------------------------------
// GC worker summary (minimal node-detail card)
// ---------------------------------------------------------------------------

/// Minimal GC-worker summary built from the cached `getDiskStatus` snapshot.
///
/// `None` when the node has no cached snapshot (polling in progress or the
/// last poll failed before any data was stored).
fn gc_worker_summary(status: Option<&GcNodeDiskStatus>) -> Option<GcWorkerSummary> {
    let status = status?;
    let (total_capacity, total_free, total_used, total_chains) = gc_disk_totals(&status.disks);
    let disks: Vec<GcWorkerDiskRow> = status
        .disks
        .iter()
        .map(|disk| {
            let used = disk.disk_capacity.saturating_sub(disk.disk_free);
            GcWorkerDiskRow {
                storage_node_id: disk.node_id,
                disk_index: disk.disk_index,
                disk_path: disk.disk_path.clone(),
                capacity_bytes: disk.disk_capacity,
                free_bytes: disk.disk_free,
                used_bytes: used,
                usage_pct: dto::usage_pct(used, disk.disk_capacity),
                total_chains: disk.total_chains,
                local_head_chains: disk.local_head_chains,
                ec_target_used_size_bytes: disk.ec_target_used_size,
                last_update_time: disk.last_update_time.clone(),
            }
        })
        .collect();
    Some(GcWorkerSummary {
        disks,
        fetched_at: status.fetched_at.clone(),
        last_error: status.last_error.clone(),
        total_capacity_bytes: total_capacity,
        total_free_bytes: total_free,
        total_used_bytes: total_used,
        usage_pct: dto::usage_pct(total_used, total_capacity),
        total_chains,
    })
}

/// `(total capacity, total free, used, total chains)` over a GC disk list.
///
/// Used = capacity − free (saturating), exactly like the Disk Status card; the
/// chain count includes non-head chains (`Σ disk.total_chains`).
fn gc_disk_totals(disks: &[GcDiskStatus]) -> (u64, u64, u64, u64) {
    let capacity = disks
        .iter()
        .fold(0u64, |acc, d| acc.saturating_add(d.disk_capacity));
    let free = disks
        .iter()
        .fold(0u64, |acc, d| acc.saturating_add(d.disk_free));
    let chains = disks
        .iter()
        .fold(0u64, |acc, d| acc.saturating_add(u64::from(d.total_chains)));
    (capacity, free, capacity.saturating_sub(free), chains)
}

#[cfg(test)]
mod tests {
    use serde_json::Value;

    use super::*;
    use hf3fs_client::AppInfo;

    fn node(hostname: &str) -> NodeInfo {
        NodeInfo {
            app: AppInfo {
                hostname: hostname.to_string(),
                ..Default::default()
            },
            ..Default::default()
        }
    }

    fn routing(entries: &[(&str, NodeInfo)]) -> RoutingInfo {
        let mut info = RoutingInfo::default();
        for (key, node) in entries {
            info.nodes.insert((*key).to_string(), node.clone());
        }
        info
    }

    #[test]
    fn node_type_and_status_filters_are_validated() {
        assert_eq!(parse_node_type_arg("STORAGE").unwrap(), NodeType::Storage);
        // Wire strings are exact (case-sensitive), like the page's enum values.
        assert!(parse_node_type_arg("storage").is_err());
        assert_eq!(node_type_names().len(), 10);
        assert_eq!(node_type_names().first().copied(), Some("MGMTD"));
        assert_eq!(
            node_type_names().last().copied(),
            Some("META_CACHE_DIRECTORY")
        );

        assert_eq!(
            parse_node_status_arg("HEARTBEAT_FAILED").unwrap(),
            NodeStatus::HeartbeatFailed
        );
        assert!(parse_node_status_arg("FAILED").is_err());
    }

    #[test]
    fn nodes_are_ordered_by_numeric_id_with_key_tiebreak() {
        let info = routing(&[
            ("10", node("ten")),
            ("2", node("two")),
            ("b", node("bee")),
            ("1", node("one")),
            ("a", node("aye")),
        ]);
        let ordered: Vec<(u32, &str)> = sorted_nodes(&info)
            .into_iter()
            .map(|(id, node)| (id, node.app.hostname.as_str()))
            .collect();
        // "a"/"b" are not numeric, collapse to id 0 (like the pages) and are
        // tie-broken by the raw map key.
        assert_eq!(
            ordered,
            vec![(0, "aye"), (0, "bee"), (1, "one"), (2, "two"), (10, "ten")]
        );
    }

    #[test]
    fn gc_disk_totals_sum_capacity_free_and_chains() {
        let disks = vec![
            GcDiskStatus {
                disk_capacity: 100,
                disk_free: 40,
                total_chains: 3,
                ..Default::default()
            },
            GcDiskStatus {
                disk_capacity: 200,
                disk_free: 100,
                total_chains: 4,
                ..Default::default()
            },
        ];
        assert_eq!(gc_disk_totals(&disks), (300, 140, 160, 7));
        assert_eq!(gc_disk_totals(&[]), (0, 0, 0, 0));
        assert!(gc_worker_summary(None).is_none());
    }

    #[test]
    fn gc_worker_summary_mirrors_the_disk_status_card() {
        let status = GcNodeDiskStatus {
            disks: vec![GcDiskStatus {
                node_id: 7,
                disk_index: 1,
                disk_path: "/data/disk1".into(),
                disk_capacity: 200,
                disk_free: 150,
                total_chains: 2,
                local_head_chains: 1,
                ec_target_used_size: 5,
                last_update_time: "2026-01-02 03:04:05".into(),
                ..Default::default()
            }],
            fetched_at: "2026-01-02 03:05:00".into(),
            last_error: None,
        };
        let summary =
            serde_json::to_value(gc_worker_summary(Some(&status)).expect("summary exists"))
                .expect("summary serializes");
        assert_eq!(summary["total_capacity_bytes"], 200);
        assert_eq!(summary["total_free_bytes"], 150);
        assert_eq!(summary["total_used_bytes"], 50);
        assert_eq!(summary["total_chains"], 2);
        assert_eq!(summary["fetched_at"], "2026-01-02 03:05:00");
        assert_eq!(summary["last_error"], Value::Null);
        assert_eq!(summary["disks"][0]["storage_node_id"], 7);
        assert_eq!(summary["disks"][0]["used_bytes"], 50);
        assert_eq!(summary["disks"][0]["local_head_chains"], 1);
        assert!((summary["usage_pct"].as_f64().unwrap() - 25.0).abs() < 1e-9);
        assert!((summary["disks"][0]["usage_pct"].as_f64().unwrap() - 25.0).abs() < 1e-9);
    }

    #[test]
    fn openapi_document_registers_both_paths_and_typed_bodies() {
        let (_, document) = routes().split_for_parts();
        let json = serde_json::to_value(&document).expect("document serializes");
        let schemas = &json["components"]["schemas"];
        for name in [
            "NodeListResponse",
            "NodeDetailResponse",
            "GcWorkerSummary",
            "GcWorkerDiskRow",
            "NodeDto",
            "Meta",
        ] {
            assert!(schemas[name].is_object(), "missing schema {name}");
        }
        // Response models use the default serde field names (snake_case).
        // Derived critical and local status are part of every node row.
        assert!(schemas["NodeDto"]["properties"]["critical"].is_object());
        assert!(schemas["NodeDto"]["properties"]["local_status"].is_object());
        let list_props = &schemas["NodeListResponse"]["properties"];
        for name in ["meta", "total", "offset", "limit", "items"] {
            assert!(list_props[name].is_object(), "missing field {name}");
        }
        let gc_props = &schemas["GcWorkerSummary"]["properties"];
        assert!(gc_props["total_capacity_bytes"].is_object());
        assert!(gc_props["total_used_bytes"].is_object());
        assert!(gc_props.get("totalCapacityBytes").is_none());

        let list_path = "/api/v1/clusters/{cluster}/nodes";
        let list = &json["paths"][list_path]["get"];
        assert_eq!(list["tags"][0], "Nodes");
        assert_eq!(
            list["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/NodeListResponse"
        );
        let query_params: Vec<&str> = list["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        for name in ["cluster", "type", "status", "hostname", "offset", "limit"] {
            assert!(query_params.contains(&name), "missing parameter {name}");
        }

        let detail_path = "/api/v1/clusters/{cluster}/nodes/{node_id}";
        let detail = &json["paths"][detail_path]["get"];
        assert_eq!(detail["tags"][0], "Nodes");
        assert_eq!(
            detail["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/NodeDetailResponse"
        );
        let path_params: Vec<&str> = detail["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert!(path_params.contains(&"cluster"));
        assert!(path_params.contains(&"node_id"));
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
        .routes(routes!(detail))
}
