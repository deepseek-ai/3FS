//! Chains API: chain list / chain detail / chain version history, chain
//! tables and chain lookup.
//!
//! Everything is derived from the cached routing-info snapshot; chain version
//! history comes from the WebUI SQLite database.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{ChainInfo, ChainTable, RoutingInfo};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::state::{ChainHistoryEntry, ChainTargetSnapshot};

use super::dto;
use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{
    cluster_scope, paginate, paging, path_id, query_u32, routing_info, ApiError, ApiResult,
};

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// Compact target reference embedded in chain rows and history entries.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTargetRef {
    pub target_id: u64,
    /// Target public state wire string (`SERVING`, `SYNCING`, ...).
    pub public_state: String,
    /// Recovery progress of a `SYNCING` target in `0..=100` (used size relative
    /// to the chain replica it is catching up with); `null` for other states
    /// and for historical snapshots.
    pub sync_progress_pct: Option<f64>,
}

/// One chain row, shared by the chains list, chain-table detail and target
/// detail responses.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainRow {
    pub chain_id: u32,
    pub version: u32,
    pub num_targets: usize,
    /// Sum of the `usedSize` of the chain's targets present in routing info.
    pub used_size_bytes: u64,
    /// CR/EC membership label: `CR`, `EC`, `CR+EC` or `-`.
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    /// Derived chain status: `SERVING`, `SYNCING`, `UNAVAILABLE`, `PARTIAL`,
    /// `CRITICAL` (serving without redundancy left) or `UNSERVICEABLE` (EC group
    /// below the reconstruction threshold).
    #[schema(value_type = String)]
    pub status: &'static str,
    /// Targets in chain order.
    pub targets: Vec<ChainTargetRef>,
}

/// `GET /api/v1/clusters/{cluster}/chains` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainListResponse {
    pub meta: Meta,
    /// Number of chains matching the filters (before pagination).
    pub total: usize,
    pub offset: usize,
    pub limit: usize,
    pub items: Vec<ChainRow>,
}

/// One chain with its full target detail and preferred target order.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainDetailChain {
    pub chain_id: u32,
    pub version: u32,
    pub num_targets: usize,
    pub used_size_bytes: u64,
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    #[schema(value_type = String)]
    pub status: &'static str,
    /// The chain's `preferred_target_order` as reported by mgmtd.
    pub preferred_target_order: Vec<u64>,
    /// Targets in chain order with node/disk resolution from routing info.
    pub targets: Vec<dto::ChainTargetDto>,
}

/// A chain table whose latest version contains the chain.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTableMembership {
    pub chain_table_id: u32,
    /// Latest version of this chain table.
    pub version: u32,
    /// CR/EC membership label of the chain table: `CR`, `EC`, `CR+EC` or `-`.
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    pub num_chains: usize,
}

/// Chain version history summary of the detail response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainHistorySummary {
    /// Number of recorded history snapshots of this chain.
    pub total: usize,
}

/// `GET /api/v1/clusters/{cluster}/chains/{chain_id}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainDetailResponse {
    pub meta: Meta,
    pub chain: ChainDetailChain,
    /// Chain tables whose latest version contains the chain, ascending by id.
    pub chain_tables: Vec<ChainTableMembership>,
    pub history: ChainHistorySummary,
}

/// One recorded chain-version snapshot.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainHistoryRow {
    pub chain_version: u32,
    /// Polling sample time that first observed the version (no timezone).
    pub recorded_at: String,
    pub targets: Vec<ChainTargetRef>,
}

/// `GET /api/v1/clusters/{cluster}/chains/{chain_id}/history` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainHistoryResponse {
    pub meta: Meta,
    /// Total number of recorded snapshots of this chain (before pagination).
    pub total: usize,
    pub offset: usize,
    pub limit: usize,
    /// Snapshots, newest first.
    pub entries: Vec<ChainHistoryRow>,
}

/// One version row of a chain table.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTableVersionRow {
    pub version: u32,
    pub num_chains: usize,
    pub description: String,
}

/// One chain table of the Chain Tables page.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTableSummaryRow {
    pub chain_table_id: u32,
    pub latest_version: u32,
    pub num_chains: usize,
    /// Sum of `usedSize` over the distinct targets of the latest version.
    pub used_size_bytes: u64,
    /// CR/EC membership label of the chain table: `CR`, `EC`, `CR+EC` or `-`.
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    /// Description of the latest version.
    pub description: String,
    /// All versions, newest first.
    pub versions: Vec<ChainTableVersionRow>,
}

/// Per chain-type totals of the Chain Tables page.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTypeSummaryRow {
    /// `CR`, `EC`, `CR+EC` or `Other` (chains in no mapped table).
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    pub chain_count: usize,
    pub used_size_bytes: u64,
}

/// Global totals of the Chain Tables page.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTablesSummary {
    pub chain_table_count: usize,
    pub chain_count: usize,
    pub used_size_bytes: u64,
}

/// `GET /api/v1/clusters/{cluster}/chain-tables` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTablesResponse {
    pub meta: Meta,
    pub total: usize,
    /// Chain tables, ascending by table id.
    pub items: Vec<ChainTableSummaryRow>,
    /// Disjoint chain classification (`CR`, `EC`, `CR+EC`, `Other`).
    pub chain_type_summary: Vec<ChainTypeSummaryRow>,
    pub summary: ChainTablesSummary,
}

/// One chain table with all its versions.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTableDetail {
    pub chain_table_id: u32,
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    /// Latest version (`0` when the table has no version).
    pub latest_version: u32,
    pub num_chains: usize,
    /// Sum of `usedSize` over the distinct targets of the latest version.
    pub used_size_bytes: u64,
    pub description: String,
    /// All versions, newest first.
    pub versions: Vec<ChainTableVersionRow>,
}

/// `GET /api/v1/clusters/{cluster}/chain-tables/{chain_table_id}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainTableDetailResponse {
    pub meta: Meta,
    pub chain_table: ChainTableDetail,
}

/// Chain status card of the chain lookup.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainLookupChain {
    pub chain_id: u32,
    pub version: u32,
    pub num_targets: usize,
    #[schema(value_type = String)]
    pub status: &'static str,
    #[schema(value_type = String)]
    pub chain_type: &'static str,
}

/// Encoding parameters of a mapping.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainLookupEncoding {
    /// Encoding type wire string (`JERASURE_RS_CAUCHY`, ...).
    #[serde(rename = "type")]
    #[schema(value_type = String)]
    pub encoding_type: &'static str,
    pub data_fragments: u32,
    pub parity_fragments: u32,
}

/// CR group of a mapping that contains the looked-up chain.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainLookupGroup {
    pub index: usize,
    pub num_groups: usize,
    pub cr_chains_per_group: usize,
    pub ec_chains_per_group: usize,
    pub cr_chain_ids: Vec<u32>,
    pub ec_chain_ids: Vec<u32>,
}

/// A chain table containing the looked-up chain (latest version).
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainLookupTable {
    pub chain_table_id: u32,
    pub version: u32,
    pub num_chains: usize,
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    pub description: String,
}

/// A CR↔EC mapping related to the looked-up chain.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainLookupMapping {
    pub mapping_id: u32,
    /// Role of the containing table in this mapping: `CR`, `EC` or `CR+EC`.
    #[schema(value_type = String)]
    pub role: &'static str,
    pub cr_chain_table_id: u32,
    pub cr_chain_table_version: u32,
    pub ec_chain_table_id: u32,
    pub ec_chain_table_version: u32,
    pub cr_group_size: u32,
    pub encoding: ChainLookupEncoding,
    /// CR/EC group of the chain; `null` when the chain is in neither table.
    pub group: Option<ChainLookupGroup>,
}

/// `GET /api/v1/clusters/{cluster}/chain-lookup` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ChainLookupResponse {
    pub meta: Meta,
    pub chain_id: u32,
    /// Whether the chain is present in the cached routing-info snapshot.
    pub in_routing_info: bool,
    /// Chain status card; `null` when the chain is not in routing info.
    pub chain: Option<ChainLookupChain>,
    /// Chain tables whose latest version contains the chain, ascending by id.
    pub containing_chain_tables: Vec<ChainLookupTable>,
    /// Related CR↔EC mappings, ascending by mapping id.
    pub mappings: Vec<ChainLookupMapping>,
}

// ---------------------------------------------------------------------------
// Derivation helpers
// ---------------------------------------------------------------------------

/// One chain row, shared by the chains list, chain-table detail and target
/// detail responses.
fn chain_row(
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    chain_id: u32,
    chain: &ChainInfo,
    cr_chains: &HashSet<u32>,
    ec_chains: &HashSet<u32>,
) -> ChainRow {
    ChainRow {
        chain_id,
        version: chain.chain_version,
        num_targets: chain.targets.len(),
        used_size_bytes: dto::chain_used_size(info, chain),
        chain_type: dto::chain_type(cr_chains, ec_chains, chain_id),
        status: dto::chain_status(health, chain),
        targets: chain_target_refs(chain, health),
    }
}

/// Compact `{target_id, public_state[, sync_progress_pct]}` targets in chain
/// order.
fn chain_target_refs(
    chain: &ChainInfo,
    health: &crate::chain_health::ChainHealth,
) -> Vec<ChainTargetRef> {
    dto::compact_targets(&chain.targets)
        .into_iter()
        .map(|(target_id, public_state)| ChainTargetRef {
            sync_progress_pct: health.target_sync_progress(target_id),
            target_id,
            public_state: public_state.to_string(),
        })
        .collect()
}

fn history_entry(entry: &ChainHistoryEntry) -> ChainHistoryRow {
    let targets: Vec<ChainTargetSnapshot> =
        serde_json::from_str(&entry.targets_json).unwrap_or_default();
    ChainHistoryRow {
        chain_version: entry.chain_version,
        recorded_at: entry.recorded_at.clone(),
        targets: targets
            .iter()
            .map(|t| ChainTargetRef {
                target_id: t.target_id,
                public_state: t.public_state.clone(),
                // Historical snapshots have no current used size to compare.
                sync_progress_pct: None,
            })
            .collect(),
    }
}

fn chain_table_version_row(ct: &ChainTable) -> ChainTableVersionRow {
    ChainTableVersionRow {
        version: ct.chain_table_version,
        num_chains: ct.chains.len(),
        description: ct.desc.clone(),
    }
}

/// Latest chains of a chain table (missing table ⇒ empty).
fn latest_chains(info: &RoutingInfo, table_id: u32) -> Vec<u32> {
    info.chain_tables
        .get(&table_id.to_string())
        .and_then(dto::latest_chain_table)
        .map(|ct| ct.chains.clone())
        .unwrap_or_default()
}

// ---------------------------------------------------------------------------
// Cached chain / target lookups (bulk derivations)
// ---------------------------------------------------------------------------
//
// The helpers below are allocation-free equivalents of the `dto` derivations
// used per table/group by [`chain_tables`]: the `dto` helpers look every chain
// and target up through `id.to_string()`, which allocates a temporary string
// per lookup. On large clusters the same ids are looked up repeatedly within
// one handler invocation, so the ids are indexed once instead.
//
// They reproduce the exact lookup semantics: routing-info map keys are matched
// canonically (a key such as `"007"` is invisible to the `get(&id.to_string())`
// calls the `dto` helpers make, and is therefore skipped here as well).

/// `target_id -> usedSize`, keyed exactly like `info.targets.get(&id.to_string())`.
fn target_used_sizes(info: &RoutingInfo) -> HashMap<u64, u64> {
    let mut sizes = HashMap::with_capacity(info.targets.len());
    for (key, target) in &info.targets {
        let Ok(target_id) = key.parse::<u64>() else {
            continue;
        };
        if target_id.to_string() == *key {
            sizes.insert(target_id, target.used_size);
        }
    }
    sizes
}

/// `chain_id -> &ChainInfo`, keyed exactly like `info.chains.get(&id.to_string())`.
fn chains_by_numeric_id(info: &RoutingInfo) -> HashMap<u32, &ChainInfo> {
    let mut chains = HashMap::with_capacity(info.chains.len());
    for (key, chain) in &info.chains {
        let Ok(chain_id) = key.parse::<u32>() else {
            continue;
        };
        if chain_id.to_string() == *key {
            chains.insert(chain_id, chain);
        }
    }
    chains
}

/// Cached equivalent of `dto::chains_used_size`: sum of `usedSize` over the
/// distinct targets of `chain_ids` (each target counted once per call).
fn chains_used_size_cached(
    chains: &HashMap<u32, &ChainInfo>,
    target_used: &HashMap<u64, u64>,
    chain_ids: &[u32],
) -> u64 {
    let mut seen = HashSet::new();
    let mut total = 0u64;
    for chain_id in chain_ids {
        let Some(chain) = chains.get(chain_id) else {
            continue;
        };
        for chain_target in &chain.targets {
            if !seen.insert(chain_target.target_id) {
                continue;
            }
            if let Some(used) = target_used.get(&chain_target.target_id) {
                total = total.saturating_add(*used);
            }
        }
    }
    total
}

/// CR/EC chain-id and chain-table-id sets, derived in one pass over the
/// CR↔EC mappings. Equivalent to `dto::cr_ec_chain_sets` + `dto::cr_ec_table_ids`
/// (which otherwise walk the mappings twice).
fn cr_ec_sets(info: &RoutingInfo) -> (HashSet<u32>, HashSet<u32>, HashSet<u32>, HashSet<u32>) {
    let mut cr_chains = HashSet::new();
    let mut ec_chains = HashSet::new();
    let mut cr_tables = HashSet::new();
    let mut ec_tables = HashSet::new();
    for mapping in info.cr_ec_mappings.values() {
        cr_tables.insert(mapping.cr_chain_table_id);
        ec_tables.insert(mapping.ec_chain_table_id);
        if let Some(table) = info
            .chain_tables
            .get(&mapping.cr_chain_table_id.to_string())
            .and_then(dto::latest_chain_table)
        {
            cr_chains.extend(table.chains.iter().copied());
        }
        if let Some(table) = info
            .chain_tables
            .get(&mapping.ec_chain_table_id.to_string())
            .and_then(dto::latest_chain_table)
        {
            ec_chains.extend(table.chains.iter().copied());
        }
    }
    (cr_chains, ec_chains, cr_tables, ec_tables)
}

/// The CR/EC group of a mapping that contains `chain_id`, mirroring the
/// chain detail CR↔EC mapping view. `None` when the chain is in neither table.
fn lookup_group(
    info: &RoutingInfo,
    _mapping_id: u32,
    mapping: &hf3fs_client::CrEcMappingInfo,
    chain_id: u32,
) -> Option<ChainLookupGroup> {
    let cr_chains = latest_chains(info, mapping.cr_chain_table_id);
    let ec_chains = latest_chains(info, mapping.ec_chain_table_id);
    if cr_chains.is_empty() && ec_chains.is_empty() {
        return None;
    }
    let group_size = mapping.cr_group_size.max(1) as usize;
    let num_groups = cr_chains.len().div_ceil(group_size);
    let ec_per_group = if num_groups > 0 {
        ec_chains.len() / num_groups
    } else {
        ec_chains.len()
    };

    let group_index = if let Some(pos) = cr_chains.iter().position(|id| *id == chain_id) {
        Some(pos / group_size)
    } else if ec_per_group > 0 {
        ec_chains
            .iter()
            .position(|id| *id == chain_id)
            .map(|pos| pos / ec_per_group)
    } else {
        None
    };
    let index = group_index?;

    let cr_start = index * group_size;
    let cr_end = (cr_start + group_size).min(cr_chains.len());
    let cr_slice: Vec<u32> = if cr_start < cr_chains.len() {
        cr_chains[cr_start..cr_end].to_vec()
    } else {
        Vec::new()
    };
    let ec_slice: Vec<u32> = if ec_per_group > 0 {
        let ec_start = index * ec_per_group;
        if ec_start < ec_chains.len() {
            let ec_end = (ec_start + ec_per_group).min(ec_chains.len());
            ec_chains[ec_start..ec_end].to_vec()
        } else {
            Vec::new()
        }
    } else {
        Vec::new()
    };

    Some(ChainLookupGroup {
        index,
        num_groups,
        cr_chains_per_group: group_size,
        ec_chains_per_group: ec_per_group,
        cr_chain_ids: cr_slice,
        ec_chain_ids: ec_slice,
    })
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/chains`
///
/// Query: `chain_table_id` (latest version membership), `status`
/// (`SERVING|SYNCING|UNAVAILABLE|PARTIAL|CRITICAL|UNSERVICEABLE`), `chain_type`
/// (`CR|EC|CR+EC|-`), `offset`, `limit`.
/// Sorted by status severity (UNAVAILABLE, UNSERVICEABLE, CRITICAL, SYNCING,
/// PARTIAL, SERVING) then by chain id.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chains",
    tag = "Chains",
    summary = "List chains",
    description = "Every chain of the cached routing-info snapshot, optionally filtered by chain-table membership (latest version), derived status and CR/EC membership label. Sorted by status severity (UNAVAILABLE, UNSERVICEABLE, CRITICAL, SYNCING, PARTIAL, SERVING) then ascending chain id, and paginated server-side.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_table_id" = Option<u32>, Query, description = "Only chains of this chain table's latest version."),
        ("status" = Option<String>, Query, description = "Only chains with this derived status: SERVING, SYNCING, UNAVAILABLE, PARTIAL, CRITICAL or UNSERVICEABLE."),
        ("chain_type" = Option<String>, Query, description = "Only chains with this CR/EC membership label: CR, EC, CR+EC or -."),
        ("offset" = Option<usize>, Query, description = "Number of items to skip (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "Chain page.", body = ChainListResponse),
        (status = 400, description = "Invalid status, chain_type, chain_table_id, offset or limit.", body = ErrorBody),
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
    let filter_chain_table_id = query_u32(&query, "chain_table_id")?;
    let filter_status = query
        .get("status")
        .map(String::as_str)
        .filter(|s| !s.is_empty());
    let filter_chain_type = query
        .get("chain_type")
        .map(String::as_str)
        .filter(|s| !s.is_empty());
    if let Some(status) = filter_status {
        if !matches!(
            status,
            "SERVING" | "SYNCING" | "UNAVAILABLE" | "PARTIAL" | "CRITICAL" | "UNSERVICEABLE"
        ) {
            return Err(ApiError::bad_request(format!(
                "invalid status '{status}'; expected SERVING, SYNCING, UNAVAILABLE, PARTIAL, CRITICAL or UNSERVICEABLE"
            )));
        }
    }
    if let Some(chain_type) = filter_chain_type {
        if !matches!(chain_type, "CR" | "EC" | "CR+EC" | "-") {
            return Err(ApiError::bad_request(format!(
                "invalid chain_type '{chain_type}'; expected CR, EC, CR+EC or -"
            )));
        }
    }

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let (cr_chains, ec_chains) = dto::cr_ec_chain_sets(info);
        // Derived once per routing-info snapshot by the cache.
        let health = super::chain_health(entry)?;

        let chain_table_chains: Option<HashSet<u32>> = filter_chain_table_id.map(|ct_id| {
            info.chain_tables
                .get(&ct_id.to_string())
                .and_then(dto::latest_chain_table)
                .map(|ct| ct.chains.iter().copied().collect())
                .unwrap_or_default()
        });

        let mut rows: Vec<(u32, &ChainInfo)> = info
            .chains
            .iter()
            .filter_map(|(key, chain)| key.parse::<u32>().ok().map(|id| (id, chain)))
            .filter(|(id, chain)| {
                if let Some(ref allowed) = chain_table_chains {
                    if !allowed.contains(id) {
                        return false;
                    }
                }
                let status = dto::chain_status(&health, chain);
                if filter_status.is_some_and(|s| status != s) {
                    return false;
                }
                let chain_type = dto::chain_type(&cr_chains, &ec_chains, *id);
                if filter_chain_type.is_some_and(|t| chain_type != t) {
                    return false;
                }
                true
            })
            .collect();
        // Sort and page the cheap `(id, &ChainInfo)` references first: the
        // routing-info snapshot of a large cluster holds many chains, and
        // building a full `ChainRow` (target list + used-size
        // dedupe) for every one of them before paging dominates the response
        // time. `sort_by_cached_key` also derives each chain's severity once.
        rows.sort_by_cached_key(|(id, chain)| {
            (
                crate::chain_health::status_order(dto::chain_status(&health, chain)),
                *id,
            )
        });
        let (total, page) = paginate(rows, paging);

        let items: Vec<ChainRow> = page
            .iter()
            .map(|(id, chain)| chain_row(info, &health, *id, chain, &cr_chains, &ec_chains))
            .collect();
        Ok(ChainListResponse {
            meta,
            total,
            offset: paging.offset,
            limit: paging.limit,
            items,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/chains/{chain_id}` — chain info, the chain
/// tables containing it (latest version) and the number of history records.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chains/{chain_id}",
    tag = "Chains",
    summary = "One chain with target detail",
    description = "Chain status card with full target detail (node/disk resolution, roles and local states), the chain tables whose latest version contains the chain, and the number of recorded version-history snapshots. Served from the cached routing-info snapshot.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_id" = String, Path, description = "Chain id (decimal; non-numeric ids return 400)."),
    ),
    responses(
        (status = 200, description = "Chain detail.", body = ChainDetailResponse),
        (status = 400, description = "Invalid chain id.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or chain not present in routing info.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, chain_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let chain_id: u32 = path_id(&chain_id, "chain id")?;
    // History count needs the database, so resolve it before taking the cache
    // read lock.
    let cluster = super::load_cluster(&state, &cluster_name).await?;
    let history_total = state.app.count_chain_history(&cluster.name, chain_id).await;

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let Some(chain) = info.chains.get(&chain_id.to_string()) else {
            return Err(ApiError::not_found(format!(
                "chain {chain_id} not found in routing info"
            )));
        };
        let (cr_chains, ec_chains) = dto::cr_ec_chain_sets(info);
        let (cr_tables, ec_tables) = dto::cr_ec_table_ids(info);

        let mut chain_tables: Vec<ChainTableMembership> = info
            .chain_tables
            .iter()
            .filter_map(|(key, versions)| {
                let ct_id: u32 = key.parse().ok()?;
                let ct = dto::latest_chain_table(versions)?;
                if !ct.chains.contains(&chain_id) {
                    return None;
                }
                let table_type = match (cr_tables.contains(&ct_id), ec_tables.contains(&ct_id)) {
                    (true, true) => "CR+EC",
                    (true, false) => "CR",
                    (false, true) => "EC",
                    (false, false) => "-",
                };
                Some(ChainTableMembership {
                    chain_table_id: ct_id,
                    version: ct.chain_table_version,
                    chain_type: table_type,
                    num_chains: ct.chains.len(),
                })
            })
            .collect();
        chain_tables.sort_by_key(|table| table.chain_table_id);

        let health = super::chain_health(entry)?;
        let row = chain_row(info, health, chain_id, chain, &cr_chains, &ec_chains);
        let chain = ChainDetailChain {
            chain_id: row.chain_id,
            version: row.version,
            num_targets: row.num_targets,
            used_size_bytes: row.used_size_bytes,
            chain_type: row.chain_type,
            status: row.status,
            preferred_target_order: chain.preferred_target_order.clone(),
            targets: dto::chain_targets_dto(chain, info, health),
        };

        Ok(ChainDetailResponse {
            meta,
            chain,
            chain_tables,
            history: ChainHistorySummary {
                total: history_total,
            },
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/chains/{chain_id}/history`
///
/// Query: `offset` (default 0), `limit` (default 10, max 500). Entries are
/// newest first. Each entry is the snapshot recorded when the WebUI first
/// observed a new chain version; `recorded_at` is the polling sample time, not
/// the exact mgmtd event time.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chains/{chain_id}/history",
    tag = "Chains",
    summary = "Chain version history",
    description = "Recorded version-change snapshots of one chain, newest first. Each entry is the snapshot recorded when the WebUI first observed a new chain version; recorded_at is the polling sample time, not the exact mgmtd event time. History lives in the WebUI SQLite database.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_id" = String, Path, description = "Chain id (decimal; non-numeric ids return 400)."),
        ("offset" = Option<usize>, Query, description = "Number of entries to skip (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 10, clamped to 1..=500)."),
    ),
    responses(
        (status = 200, description = "History page.", body = ChainHistoryResponse),
        (status = 400, description = "Invalid chain id, offset or limit.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or chain not present in routing info.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn history(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, chain_id)): Path<(String, String)>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let chain_id: u32 = path_id(&chain_id, "chain id")?;
    let offset = match query.get("offset").map(String::as_str) {
        Some(v) if !v.is_empty() => v
            .parse::<usize>()
            .map_err(|_| ApiError::bad_request(format!("invalid offset '{v}'")))?,
        _ => 0,
    };
    let limit = match query.get("limit").map(String::as_str) {
        Some(v) if !v.is_empty() => v
            .parse::<usize>()
            .map_err(|_| ApiError::bad_request(format!("invalid limit '{v}'")))?,
        _ => 10,
    }
    .clamp(1, 500);

    let cluster = super::load_cluster(&state, &cluster_name).await?;
    // Existence check plus freshness metadata; done before the DB query.
    let history = state
        .app
        .get_chain_history(&cluster.name, chain_id, limit, offset)
        .await;
    let total = state.app.count_chain_history(&cluster.name, chain_id).await;

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        if !info.chains.contains_key(&chain_id.to_string()) {
            return Err(ApiError::not_found(format!(
                "chain {chain_id} not found in routing info"
            )));
        }
        let entries: Vec<ChainHistoryRow> = history.iter().map(history_entry).collect();
        Ok(ChainHistoryResponse {
            meta,
            total,
            offset,
            limit,
            entries,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/chain-tables` — the Chain Tables page:
/// per-table summary plus the global "target used size by chain type" summary.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chain-tables",
    tag = "Chains",
    summary = "Chain tables with per-type usage summary",
    description = "Every chain table of the cached routing-info snapshot with its latest version, all versions (newest first) and the used size of its targets, plus a disjoint CR/EC/CR+EC/Other classification of all chains with their used sizes and global totals. Mirrors the Chain Tables page.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
    ),
    responses(
        (status = 200, description = "Chain tables page.", body = ChainTablesResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn chain_tables(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        // One pass over the CR↔EC mappings produces both classifications.
        let (cr_chains, ec_chains, cr_tables, ec_tables) = cr_ec_sets(info);
        // Index chains and target used sizes once; the per-table and per-group
        // used-size sums below reuse them instead of re-deriving (and
        // re-allocating) ids for every chain and target lookup.
        let chains = chains_by_numeric_id(info);
        let target_used = target_used_sizes(info);

        let mut items: Vec<ChainTableSummaryRow> = info
            .chain_tables
            .iter()
            .filter_map(|(key, versions)| {
                let ct_id: u32 = key.parse().ok()?;
                let latest = dto::latest_chain_table(versions)?;
                let table_type = match (cr_tables.contains(&ct_id), ec_tables.contains(&ct_id)) {
                    (true, true) => "CR+EC",
                    (true, false) => "CR",
                    (false, true) => "EC",
                    (false, false) => "-",
                };
                let versions: Vec<ChainTableVersionRow> = dto::chain_table_versions(versions)
                    .into_iter()
                    .map(chain_table_version_row)
                    .collect();
                Some(ChainTableSummaryRow {
                    chain_table_id: ct_id,
                    latest_version: latest.chain_table_version,
                    num_chains: latest.chains.len(),
                    used_size_bytes: chains_used_size_cached(&chains, &target_used, &latest.chains),
                    chain_type: table_type,
                    description: latest.desc.clone(),
                    versions,
                })
            })
            .collect();
        items.sort_by_key(|row| row.chain_table_id);

        // Global classification of every routing chain into disjoint groups.
        let mut group_chain_ids: Vec<(&'static str, Vec<u32>)> = vec![
            ("CR", Vec::new()),
            ("EC", Vec::new()),
            ("CR+EC", Vec::new()),
            ("Other", Vec::new()),
        ];
        for key in info.chains.keys() {
            let Ok(chain_id) = key.parse::<u32>() else {
                continue;
            };
            let index = match (cr_chains.contains(&chain_id), ec_chains.contains(&chain_id)) {
                (true, false) => 0,
                (false, true) => 1,
                (true, true) => 2,
                (false, false) => 3,
            };
            group_chain_ids[index].1.push(chain_id);
        }
        let chain_type_summary: Vec<ChainTypeSummaryRow> = group_chain_ids
            .iter()
            .map(|(chain_type, chain_ids)| ChainTypeSummaryRow {
                chain_type,
                chain_count: chain_ids.len(),
                used_size_bytes: chains_used_size_cached(&chains, &target_used, chain_ids),
            })
            .collect();
        let all_chain_ids: Vec<u32> = info
            .chains
            .keys()
            .filter_map(|key| key.parse::<u32>().ok())
            .collect();

        Ok(ChainTablesResponse {
            meta,
            total: items.len(),
            items,
            chain_type_summary,
            summary: ChainTablesSummary {
                chain_table_count: info.chain_tables.len(),
                chain_count: all_chain_ids.len(),
                used_size_bytes: chains_used_size_cached(&chains, &target_used, &all_chain_ids),
            },
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/chain-tables/{chain_table_id}` — all
/// versions of one chain table and the chains of its latest version.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chain-tables/{chain_table_id}",
    tag = "Chains",
    summary = "One chain table with all versions",
    description = "Metadata and every version of one chain table (newest first): latest version, chain count, deduplicated target used size and description, from the cached routing-info snapshot. The table's chains are NOT embedded (large tables can hold many chains) — use `GET /clusters/{cluster}/chains?chain_table_id={id}` with offset/limit for a paginated list. A missing chain table is a 404.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_table_id" = String, Path, description = "Chain table id (decimal; non-numeric ids return 400)."),
    ),
    responses(
        (status = 200, description = "Chain table detail.", body = ChainTableDetailResponse),
        (status = 400, description = "Invalid chain table id.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or chain table not present in routing info.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn chain_table_detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, chain_table_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let chain_table_id: u32 = path_id(&chain_table_id, "chain table id")?;
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let Some(versions) = info.chain_tables.get(&chain_table_id.to_string()) else {
            return Err(ApiError::not_found(format!(
                "chain table {chain_table_id} not found in routing info"
            )));
        };
        let latest = dto::latest_chain_table(versions);
        let (cr_tables, ec_tables) = dto::cr_ec_table_ids(info);
        let table_type = match (
            cr_tables.contains(&chain_table_id),
            ec_tables.contains(&chain_table_id),
        ) {
            (true, true) => "CR+EC",
            (true, false) => "CR",
            (false, true) => "EC",
            (false, false) => "-",
        };
        let version_rows: Vec<ChainTableVersionRow> = dto::chain_table_versions(versions)
            .into_iter()
            .map(chain_table_version_row)
            .collect();
        Ok(ChainTableDetailResponse {
            meta,
            chain_table: ChainTableDetail {
                chain_table_id,
                chain_type: table_type,
                latest_version: latest.map(|ct| ct.chain_table_version).unwrap_or(0),
                num_chains: latest.map(|ct| ct.chains.len()).unwrap_or(0),
                used_size_bytes: latest
                    .map(|ct| dto::chains_used_size(info, &ct.chains))
                    .unwrap_or(0),
                description: latest.map(|ct| ct.desc.clone()).unwrap_or_default(),
                versions: version_rows,
            },
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/chain-lookup?chain_id=N` — which chain
/// tables contain a chain and how it relates to the CR↔EC mappings.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/chain-lookup",
    tag = "Chains",
    summary = "Chain lookup across chain tables and CR/EC mappings",
    description = "Given a chain id, returns its status card (null when not in routing info), the chain tables whose latest version contains it, and the related CR↔EC mappings with the CR/EC group the chain belongs to (null when it is in neither table). Matches the CR↔EC mapping card on the chain detail page.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("chain_id" = u32, Query, description = "Chain id to look up (required)."),
    ),
    responses(
        (status = 200, description = "Chain lookup result.", body = ChainLookupResponse),
        (status = 400, description = "Missing or invalid chain_id.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn chain_lookup(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let chain_id = match query.get("chain_id").map(String::as_str) {
        Some(v) if !v.trim().is_empty() => v
            .trim()
            .parse::<u32>()
            .map_err(|_| ApiError::bad_request(format!("invalid chain id '{v}'")))?,
        _ => {
            return Err(ApiError::bad_request(
                "chain_id query parameter is required",
            ))
        }
    };

    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let meta = meta_of(cluster, entry);
        let info = routing_info(entry)?;
        let (cr_chains, ec_chains) = dto::cr_ec_chain_sets(info);
        let (cr_tables, ec_tables) = dto::cr_ec_table_ids(info);
        let health = super::chain_health(entry)?;

        // Chain status card.
        let chain = info
            .chains
            .get(&chain_id.to_string())
            .map(|chain| ChainLookupChain {
                chain_id,
                version: chain.chain_version,
                num_targets: chain.targets.len(),
                status: dto::chain_status(health, chain),
                chain_type: dto::chain_type(&cr_chains, &ec_chains, chain_id),
            });
        let in_routing_info = chain.is_some();

        // Chain tables whose latest version contains the chain.
        let mut containing_tables: Vec<(u32, ChainLookupTable)> = Vec::new();
        let mut containing_ids: HashSet<u32> = HashSet::new();
        for (key, versions) in &info.chain_tables {
            let Ok(ct_id) = key.parse::<u32>() else {
                continue;
            };
            let Some(ct) = dto::latest_chain_table(versions) else {
                continue;
            };
            if !ct.chains.contains(&chain_id) {
                continue;
            }
            containing_ids.insert(ct_id);
            let table_type = match (cr_tables.contains(&ct_id), ec_tables.contains(&ct_id)) {
                (true, true) => "CR+EC",
                (true, false) => "CR",
                (false, true) => "EC",
                (false, false) => "-",
            };
            containing_tables.push((
                ct_id,
                ChainLookupTable {
                    chain_table_id: ct_id,
                    version: ct.chain_table_version,
                    num_chains: ct.chains.len(),
                    chain_type: table_type,
                    description: ct.desc.clone(),
                },
            ));
        }
        containing_tables.sort_by_key(|(id, _)| *id);
        let containing_chain_tables: Vec<ChainLookupTable> =
            containing_tables.into_iter().map(|(_, v)| v).collect();

        // Mappings whose CR or EC table is one of the containing tables.
        let mut mappings: Vec<(u32, ChainLookupMapping)> = info
            .cr_ec_mappings
            .iter()
            .filter_map(|(key, mapping)| {
                let mapping_id: u32 = key.parse().ok()?;
                let is_cr = containing_ids.contains(&mapping.cr_chain_table_id);
                let is_ec = containing_ids.contains(&mapping.ec_chain_table_id);
                if !is_cr && !is_ec {
                    return None;
                }
                let role = match (is_cr, is_ec) {
                    (true, true) => "CR+EC",
                    (true, false) => "CR",
                    (false, _) => "EC",
                };
                let group = lookup_group(info, mapping_id, mapping, chain_id);
                Some((
                    mapping_id,
                    ChainLookupMapping {
                        mapping_id,
                        role,
                        cr_chain_table_id: mapping.cr_chain_table_id,
                        cr_chain_table_version: mapping.cr_chain_table_version,
                        ec_chain_table_id: mapping.ec_chain_table_id,
                        ec_chain_table_version: mapping.ec_chain_table_version,
                        cr_group_size: mapping.cr_group_size,
                        encoding: ChainLookupEncoding {
                            encoding_type: components::encoding_type_str(
                                &mapping.encoding_args.encoding_type,
                            ),
                            data_fragments: mapping.encoding_args.data_fragments,
                            parity_fragments: mapping.encoding_args.parity_fragments,
                        },
                        group,
                    },
                ))
            })
            .collect();
        mappings.sort_by_key(|(id, _)| *id);
        let mappings: Vec<ChainLookupMapping> = mappings.into_iter().map(|(_, v)| v).collect();

        Ok(ChainLookupResponse {
            meta,
            chain_id,
            in_routing_info,
            chain,
            containing_chain_tables,
            mappings,
        })
    })
    .await
}

// ---------------------------------------------------------------------------
// Tests — cached bulk derivations must equal the shared dto helpers
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{ChainTargetInfo, CrEcMappingInfo, PublicTargetState, TargetInfo};

    fn chain(chain_id: u32, target_ids: &[u64]) -> ChainInfo {
        ChainInfo {
            chain_id,
            chain_version: 1,
            targets: target_ids
                .iter()
                .map(|target_id| ChainTargetInfo {
                    target_id: *target_id,
                    public_state: PublicTargetState::Serving,
                })
                .collect(),
            preferred_target_order: Vec::new(),
        }
    }

    fn target(target_id: u64, used_size: u64) -> TargetInfo {
        TargetInfo {
            target_id,
            used_size,
            ..Default::default()
        }
    }

    fn chain_table(chain_table_id: u32, version: u32, chains: Vec<u32>) -> ChainTable {
        ChainTable {
            chain_table_id,
            chain_table_version: version,
            chains,
            desc: String::new(),
        }
    }

    /// Routing info with a duplicated target inside a chain, a target shared by
    /// two chains and non-canonical id keys (invisible to `to_string()` lookups).
    fn fixture() -> RoutingInfo {
        let mut info = RoutingInfo::default();
        info.chains
            .insert("10".to_string(), chain(10, &[100, 101, 100]));
        info.chains.insert("11".to_string(), chain(11, &[101, 102]));
        info.chains.insert("007".to_string(), chain(7, &[107]));
        info.targets.insert("100".to_string(), target(100, 10));
        info.targets.insert("101".to_string(), target(101, 20));
        info.targets.insert("102".to_string(), target(102, 30));
        info.targets.insert("107".to_string(), target(107, 70));
        info.targets.insert("0103".to_string(), target(103, 40));
        info.chain_tables.insert(
            "1".to_string(),
            HashMap::from([("3".to_string(), chain_table(1, 3, vec![10, 11]))]),
        );
        info.chain_tables.insert(
            "2".to_string(),
            HashMap::from([("4".to_string(), chain_table(2, 4, vec![10]))]),
        );
        info.cr_ec_mappings.insert(
            "1".to_string(),
            CrEcMappingInfo {
                cr_ec_mapping_id: 1,
                cr_chain_table_id: 1,
                cr_chain_table_version: 3,
                ec_chain_table_id: 2,
                ec_chain_table_version: 4,
                cr_group_size: 2,
                ..Default::default()
            },
        );
        info
    }

    #[test]
    fn cached_used_sizes_match_the_shared_helper() {
        let info = fixture();
        let chains = chains_by_numeric_id(&info);
        let target_used = target_used_sizes(&info);
        for chain_ids in [
            vec![],
            vec![10],
            vec![11],
            vec![10, 11],
            vec![7],
            vec![7, 10, 11],
            vec![99],
            vec![10, 10, 11],
        ] {
            assert_eq!(
                chains_used_size_cached(&chains, &target_used, &chain_ids),
                dto::chains_used_size(&info, &chain_ids),
                "chain ids {chain_ids:?}"
            );
        }
    }

    #[test]
    fn one_pass_cr_ec_sets_match_the_shared_helpers() {
        let info = fixture();
        let (cr_chains, ec_chains, cr_tables, ec_tables) = cr_ec_sets(&info);
        assert_eq!((cr_chains, ec_chains), dto::cr_ec_chain_sets(&info));
        assert_eq!((cr_tables, ec_tables), dto::cr_ec_table_ids(&info));
    }

    #[test]
    fn chain_target_refs_carry_sync_progress_and_expose_it_in_openapi() {
        let mut info = RoutingInfo::default();
        info.chains.insert(
            "400".to_string(),
            ChainInfo {
                chain_id: 400,
                targets: vec![
                    ChainTargetInfo {
                        target_id: 4001,
                        public_state: PublicTargetState::Serving,
                    },
                    ChainTargetInfo {
                        target_id: 4002,
                        public_state: PublicTargetState::Syncing,
                    },
                ],
                ..Default::default()
            },
        );
        info.targets.insert(
            "4001".to_string(),
            TargetInfo {
                target_id: 4001,
                used_size: 800,
                ..Default::default()
            },
        );
        info.targets.insert(
            "4002".to_string(),
            TargetInfo {
                target_id: 4002,
                used_size: 200,
                ..Default::default()
            },
        );
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let refs = chain_target_refs(&info.chains["400"], &health);
        assert_eq!(refs[0].sync_progress_pct, None);
        assert_eq!(refs[1].sync_progress_pct, Some(25.0));

        let (_, document) = routes().split_for_parts();
        let json = serde_json::to_value(&document).expect("document serializes");
        assert!(
            json["components"]["schemas"]["ChainTargetRef"]["properties"]["sync_progress_pct"]
                .is_object(),
            "ChainTargetRef must expose sync_progress_pct"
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
        .routes(routes!(list))
        .routes(routes!(detail))
        .routes(routes!(history))
        .routes(routes!(chain_tables))
        .routes(routes!(chain_table_detail))
        .routes(routes!(chain_lookup))
}
