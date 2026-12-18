//! Targets API: paginated target list and target detail (including the
//! enclosing chain and its targets).
//!
//! All data is served from the cached routing-info snapshot.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{PublicTargetState, TargetInfo};
use serde::Serialize;
use utoipa::ToSchema;

use crate::context::WrappedState;

use super::dto::{self, ChainTargetDto, TargetDto};
use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{
    cluster_scope, paginate, paging, path_id, query_bool, query_u32, routing_info, ApiError,
    ApiResult,
};

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/targets` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct TargetListResponse {
    pub meta: Meta,
    /// Number of targets matching the filters (before paging).
    pub total: usize,
    /// Offset of the first returned row.
    pub offset: usize,
    /// Effective page size after clamping to `1..=2000`.
    pub limit: usize,
    pub items: Vec<TargetDto>,
}

/// `GET /api/v1/clusters/{cluster}/targets/{target_id}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct TargetDetailResponse {
    pub meta: Meta,
    pub target: TargetDto,
    /// Enclosing chain; `null` when the target's `chain_id` is absent from the
    /// routing info.
    pub chain: Option<TargetChainDetail>,
}

/// Enclosing chain of a target, including the role of every target in it.
#[derive(Debug, Serialize, ToSchema)]
pub struct TargetChainDetail {
    pub chain_id: u32,
    /// Chain version from the routing info.
    pub version: u32,
    pub num_targets: usize,
    /// Derived chain status: `SERVING`, `SYNCING`, `UNAVAILABLE`, `PARTIAL`,
    /// `CRITICAL` (serving without redundancy left) or `UNSERVICEABLE` (EC group
    /// below the reconstruction threshold).
    #[schema(value_type = String)]
    pub status: &'static str,
    /// Sum of `used_size` over the chain's distinct targets.
    pub used_size_bytes: u64,
    /// Preferred target order of the chain (target ids).
    pub preferred_target_order: Vec<u64>,
    /// Targets in the chain's canonical order, with their derived role.
    pub targets: Vec<ChainTargetDto>,
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// Sort order for target public states (`LASTSRV` first, then hard failures,
/// then transient states, SERVING last), identical to the Targets page.
fn state_order(state: PublicTargetState) -> u8 {
    use PublicTargetState::*;
    match state {
        Lastsrv => 0,
        Offline | Invalid => 1,
        Syncing | Waiting => 2,
        Serving => 3,
    }
}

/// `GET /api/v1/clusters/{cluster}/targets`
///
/// Sorted by state severity (LASTSRV, then OFFLINE/INVALID, then
/// SYNCING/WAITING, then SERVING) and then by target id.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/targets",
    tag = "Targets",
    summary = "List targets of a cluster",
    description = "One row per target of the cached routing info, with chain type (CR / EC / CR+EC / -) derived from the latest CR↔EC chain tables and the derived status of the enclosing chain (`SERVING`, `SYNCING`, `UNAVAILABLE`, `PARTIAL`, `CRITICAL` or `UNSERVICEABLE`; `-` when the chain is absent). Sorted by state severity (LASTSRV, then OFFLINE/INVALID, then SYNCING/WAITING, then SERVING) and then by numeric target id ascending. Rows are paginated server-side; the filters narrow the row set and `total` counts the matching targets before paging. No live mgmtd RPC is issued.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_id" = Option<u32>, Query, description = "Only targets of this chain id."),
        ("node_id" = Option<u32>, Query, description = "Only targets located on this node id."),
        ("disk_index" = Option<u32>, Query, description = "Only targets on this disk index of their node."),
        ("state" = Option<String>, Query, description = "Only targets in this public state: `SERVING`, `LASTSRV`, `SYNCING`, `WAITING`, `OFFLINE` or `INVALID` (case-insensitive). Alias: `public_state`."),
        ("public_state" = Option<String>, Query, description = "Alias of `state` (used when `state` is absent)."),
        ("chain_table_id" = Option<u32>, Query, description = "Only targets of the chains in the latest version of this chain table."),
        ("disabled" = Option<bool>, Query, description = "Only disabled (true) or enabled (false) targets; `1`/`true`/`yes`/`on` mean true."),
        ("offset" = Option<usize>, Query, description = "Rows to skip (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "Paginated target rows.", body = TargetListResponse),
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
    let paging = paging(&query)?;
    let filter_chain_id = query_u32(&query, "chain_id")?;
    let filter_node_id = query_u32(&query, "node_id")?;
    let filter_disk_index = query_u32(&query, "disk_index")?;
    let filter_chain_table_id = query_u32(&query, "chain_table_id")?;
    let filter_disabled = query_bool(&query, "disabled");
    let filter_state = match query.get("state").or_else(|| query.get("public_state")) {
        Some(raw) if !raw.is_empty() => Some(parse_public_state(raw)?),
        _ => None,
    };

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let (cr_chains, ec_chains) = dto::cr_ec_chain_sets(info);
        // Cached derived chain status for the per-target `chain_status` field.
        let health = super::chain_health(entry)?;

        // `chain_table_id` restricts to the targets of the chains in the latest
        // version of that chain table.
        let chain_table_targets: Option<HashSet<u64>> = filter_chain_table_id.map(|ct_id| {
            let mut targets = HashSet::new();
            if let Some(versions) = info.chain_tables.get(&ct_id.to_string()) {
                if let Some(ct) = dto::latest_chain_table(versions) {
                    for chain_id in &ct.chains {
                        if let Some(chain) = info.chains.get(&chain_id.to_string()) {
                            targets.extend(chain.targets.iter().map(|t| t.target_id));
                        }
                    }
                }
            }
            targets
        });

        let mut rows: Vec<(u64, &TargetInfo)> = info
            .targets
            .iter()
            .filter_map(|(key, target)| key.parse::<u64>().ok().map(|id| (id, target)))
            .filter(|(id, target)| {
                if filter_chain_id.is_some_and(|cid| target.chain_id != cid) {
                    return false;
                }
                if filter_node_id.is_some_and(|nid| target.node_id != Some(nid)) {
                    return false;
                }
                if filter_disk_index.is_some_and(|di| target.disk_index != Some(di)) {
                    return false;
                }
                if filter_state.is_some_and(|s| target.public_state != s) {
                    return false;
                }
                if filter_disabled.is_some_and(|d| target.disabled != d) {
                    return false;
                }
                if let Some(ref allowed) = chain_table_targets {
                    if !allowed.contains(id) {
                        return false;
                    }
                }
                true
            })
            .collect();
        rows.sort_by_key(|(id, target)| (state_order(target.public_state), *id));

        // Page over the cheap `(id, &TargetInfo)` refs and build the DTOs (which
        // clone every string field) only for the requested page. Building them
        // for every target of a large cluster dominated the request time.
        let (total, page) = paginate(rows, paging);
        let items: Vec<TargetDto> = page
            .into_iter()
            .map(|(id, target)| {
                let chain_status = info
                    .chains
                    .get(&target.chain_id.to_string())
                    .map(|chain| health.status(chain))
                    .unwrap_or("-");
                dto::target_dto(
                    id,
                    target,
                    &cr_chains,
                    &ec_chains,
                    chain_status,
                    health.target_sync_progress(id),
                )
            })
            .collect();
        Ok(TargetListResponse {
            meta,
            total,
            offset: paging.offset,
            limit: paging.limit,
            items,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/targets/{target_id}` — target info plus the
/// enclosing chain (version, status, preferred target order and target roles).
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/targets/{target_id}",
    tag = "Targets",
    summary = "One target and its chain",
    description = "Target row plus the enclosing chain from the cached routing info: chain version, derived status, used size, preferred target order and every target of the chain with its role (`HEAD`, `MIDDLE`, `TAIL` or `HEAD+TAIL`). `chain` is `null` when the target's chain id is absent from the routing info.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("target_id" = u64, Path, description = "Numeric target id (non-numeric is 400)."),
    ),
    responses(
        (status = 200, description = "Target and its enclosing chain.", body = TargetDetailResponse),
        (status = 400, description = "Target id is not a number.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or target not in routing info.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, target_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let target_id: u64 = path_id(&target_id, "target id")?;
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let Some(target) = info.targets.get(&target_id.to_string()) else {
            return Err(ApiError::not_found(format!(
                "target {target_id} not found in routing info"
            )));
        };
        let (cr_chains, ec_chains) = dto::cr_ec_chain_sets(info);
        let health = super::chain_health(entry)?;
        let target_chain_status = info
            .chains
            .get(&target.chain_id.to_string())
            .map(|chain| health.status(chain))
            .unwrap_or("-");
        let target = dto::target_dto(
            target_id,
            target,
            &cr_chains,
            &ec_chains,
            target_chain_status,
            health.target_sync_progress(target_id),
        );

        let chain = info
            .chains
            .get(&target.chain_id.to_string())
            .map(|chain| TargetChainDetail {
                chain_id: chain.chain_id,
                version: chain.chain_version,
                num_targets: chain.targets.len(),
                status: dto::chain_status(health, chain),
                used_size_bytes: dto::chain_used_size(info, chain),
                preferred_target_order: chain.preferred_target_order.clone(),
                targets: dto::chain_targets_dto(chain, info, health),
            });

        Ok(TargetDetailResponse {
            meta,
            target,
            chain,
        })
    })
    .await
}

/// Parse a public target state name (`SERVING`, `OFFLINE`, ...).
fn parse_public_state(raw: &str) -> Result<PublicTargetState, ApiError> {
    use PublicTargetState::*;
    let upper = raw.to_ascii_uppercase();
    match upper.as_str() {
        "INVALID" => Ok(Invalid),
        "SERVING" => Ok(Serving),
        "LASTSRV" => Ok(Lastsrv),
        "SYNCING" => Ok(Syncing),
        "WAITING" => Ok(Waiting),
        "OFFLINE" => Ok(Offline),
        _ => Err(ApiError::bad_request(format!(
            "invalid state '{raw}'; expected one of {}",
            ALL_PUBLIC_STATES.join(", ")
        ))),
    }
}

/// Public target state names, in display order.
pub const ALL_PUBLIC_STATES: [&str; 6] = [
    "SERVING", "LASTSRV", "SYNCING", "WAITING", "OFFLINE", "INVALID",
];

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn public_state_filter_is_case_insensitive_and_validated() {
        assert_eq!(
            parse_public_state("serving").unwrap(),
            PublicTargetState::Serving
        );
        assert_eq!(
            parse_public_state("LastSrv").unwrap(),
            PublicTargetState::Lastsrv
        );
        assert!(parse_public_state("BOGUS").is_err());
    }

    #[test]
    fn state_order_ranks_lastsrv_above_offline() {
        use PublicTargetState::*;
        let order: Vec<u8> = [Lastsrv, Offline, Invalid, Syncing, Waiting, Serving]
            .iter()
            .map(|state| state_order(*state))
            .collect();
        assert_eq!(order, vec![0, 1, 1, 2, 2, 3]);
        assert!(order[0] < order[1], "LASTSRV sorts before OFFLINE");
    }

    #[test]
    fn openapi_document_registers_both_paths_and_typed_bodies() {
        let (_, document) = routes().split_for_parts();
        let json = serde_json::to_value(&document).expect("document serializes");
        let schemas = &json["components"]["schemas"];
        for name in [
            "TargetListResponse",
            "TargetDetailResponse",
            "TargetChainDetail",
            "TargetDto",
            "ChainTargetDto",
            "Meta",
        ] {
            assert!(schemas[name].is_object(), "missing schema {name}");
        }
        // Response models use the default serde field names (snake_case).
        let list_props = &schemas["TargetListResponse"]["properties"];
        for name in ["meta", "total", "offset", "limit", "items"] {
            assert!(list_props[name].is_object(), "missing field {name}");
        }
        let target_props = &schemas["TargetDto"]["properties"];
        for name in [
            "target_id",
            "chain_id",
            "chain_status",
            "chain_type",
            "sync_progress_pct",
        ] {
            assert!(
                target_props[name].is_object(),
                "missing TargetDto field {name}"
            );
        }
        assert!(
            schemas["ChainTargetDto"]["properties"]["sync_progress_pct"].is_object(),
            "ChainTargetDto must expose sync_progress_pct"
        );
        let chain_props = &schemas["TargetChainDetail"]["properties"];
        for name in [
            "chain_id",
            "version",
            "num_targets",
            "status",
            "used_size_bytes",
            "preferred_target_order",
            "targets",
        ] {
            assert!(chain_props[name].is_object(), "missing field {name}");
        }
        assert!(chain_props.get("usedSizeBytes").is_none());

        let list_path = "/api/v1/clusters/{cluster}/targets";
        let list = &json["paths"][list_path]["get"];
        assert_eq!(list["tags"][0], "Targets");
        assert_eq!(
            list["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/TargetListResponse"
        );
        let params: Vec<&str> = list["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        for name in [
            "cluster",
            "chain_id",
            "node_id",
            "disk_index",
            "state",
            "public_state",
            "chain_table_id",
            "disabled",
            "offset",
            "limit",
        ] {
            assert!(params.contains(&name), "missing parameter {name}");
        }

        let detail_path = "/api/v1/clusters/{cluster}/targets/{target_id}";
        let detail = &json["paths"][detail_path]["get"];
        assert_eq!(detail["tags"][0], "Targets");
        assert_eq!(
            detail["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/TargetDetailResponse"
        );
        let path_params: Vec<&str> = detail["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert!(path_params.contains(&"cluster"));
        assert!(path_params.contains(&"target_id"));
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
