//! Shared DTOs and pure derivation helpers used by the `/api/v1` handlers.
//!
//! These mirror what the HTML pages display, but keep raw machine-readable
//! values (byte counts, enum names) instead of formatted HTML/text.

use std::collections::HashSet;

use hf3fs_client::{
    ChainInfo, ChainTable, ChainTargetInfo, NodeInfo, ReleaseVersion, RoutingInfo, TargetInfo,
};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;

// ---------------------------------------------------------------------------
// Node
// ---------------------------------------------------------------------------

/// Release version in both structured and WebUI-formatted form.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ReleaseVersionDto {
    pub major_version: u8,
    pub minor_version: u8,
    pub patch_version: u8,
    pub commit_hash_short: u32,
    pub build_time_in_seconds: u64,
    pub build_pipeline_id: u32,
    /// The same version formatted the way the Nodes page shows it.
    pub display: String,
}

impl ReleaseVersionDto {
    pub fn new(v: &ReleaseVersion) -> Self {
        Self {
            major_version: v.major_version,
            minor_version: v.minor_version,
            patch_version: v.patch_version,
            commit_hash_short: v.commit_hash_short,
            build_time_in_seconds: v.build_time_in_seconds,
            build_pipeline_id: v.build_pipeline_id,
            display: components::format_release_version(v),
        }
    }
}

/// Service group as reported by the node (`services` names + endpoints).
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ServiceGroupDto {
    pub services: Vec<String>,
    pub endpoints: Vec<String>,
}

/// A node row as shown on the Nodes and Storages pages.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct NodeDto {
    pub node_id: u32,
    pub hostname: String,
    #[schema(value_type = String)]
    pub node_type: &'static str,
    #[schema(value_type = String)]
    pub status: &'static str,
    pub last_heartbeat: String,
    pub pid: u32,
    pub podname: String,
    pub config_version: u64,
    #[schema(value_type = String)]
    pub config_status: &'static str,
    pub release_version: ReleaseVersionDto,
    pub tags: Vec<TagDto>,
    pub service_groups: Vec<ServiceGroupDto>,
    /// Endpoints of all service groups except `Core` — what the node detail
    /// page shows in its Endpoints row.
    pub endpoints: Vec<String>,
    /// Derived node state: at least one of its disks carries a critical
    /// target (the last SERVING replica of a multi-target chain, or a SERVING
    /// target of a `CRITICAL`/`UNSERVICEABLE` chain).
    pub critical: bool,
    /// Derived local status of the node, as shown in the Nodes page's
    /// `Local Status` column: `CRITICAL` (a critical target lives on it),
    /// `SYNCING` (at least one target on it is syncing) or `OK`.
    #[schema(value_type = String)]
    pub local_status: &'static str,
}

#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct TagDto {
    pub key: String,
    pub value: String,
}

/// Build the shared node DTO. `node_id` is the routing-info map key parsed to
/// `u32`; unknown/non-numeric keys collapse to 0 like the pages do.
pub fn node_dto(
    node_id: u32,
    node: &NodeInfo,
    health: &crate::chain_health::ChainHealth,
) -> NodeDto {
    let endpoints: Vec<String> = node
        .app
        .service_groups
        .iter()
        .filter(|sg| !sg.services.iter().any(|s| s == "Core"))
        .flat_map(|sg| sg.endpoints.iter().cloned())
        .collect();
    NodeDto {
        node_id,
        hostname: node.app.hostname.clone(),
        node_type: components::node_type_str(&node.node_type),
        status: components::node_status_str(&node.status),
        last_heartbeat: node.last_heartbeat_ts.clone(),
        pid: node.app.pid,
        podname: node.app.podname.clone(),
        config_version: node.config_version,
        config_status: components::config_status_str(&node.config_status),
        release_version: ReleaseVersionDto::new(&node.app.release_version),
        tags: node
            .tags
            .iter()
            .map(|t| TagDto {
                key: t.key.clone(),
                value: t.value.clone(),
            })
            .collect(),
        service_groups: node
            .app
            .service_groups
            .iter()
            .map(|sg| ServiceGroupDto {
                services: sg.services.clone(),
                endpoints: sg.endpoints.clone(),
            })
            .collect(),
        endpoints,
        critical: health.is_critical_node(node_id),
        local_status: health.node_local_status(node_id),
    }
}

/// Parse a routing-info node id key the way the pages do.
pub fn parse_node_id(key: &str) -> u32 {
    key.parse::<u32>().unwrap_or(0)
}

// ---------------------------------------------------------------------------
// Target
// ---------------------------------------------------------------------------

/// Target row as shown on the Targets page.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct TargetDto {
    pub target_id: u64,
    pub chain_id: u32,
    pub node_id: Option<u32>,
    pub disk_index: Option<u32>,
    #[schema(value_type = String)]
    pub public_state: &'static str,
    #[schema(value_type = String)]
    pub local_state: &'static str,
    pub used_size_bytes: u64,
    pub disabled: bool,
    pub disabled_timestamp: String,
    pub disabled_persist_timestamp: String,
    /// `CR`, `EC`, `CR+EC` or `-` (chains membership via CR↔EC mappings).
    #[schema(value_type = String)]
    pub chain_type: &'static str,
    /// Derived status of the enclosing chain (`CRITICAL`/`UNSERVICEABLE`
    /// included); `-` when the chain is absent from the routing snapshot.
    #[schema(value_type = String)]
    pub chain_status: &'static str,
    /// Recovery progress of a `SYNCING` target in `0..=100` (its used size
    /// relative to the chain replica it is catching up with); `null` for every
    /// other state.
    pub sync_progress_pct: Option<f64>,
}

pub fn target_dto(
    target_id: u64,
    target: &TargetInfo,
    cr_chains: &HashSet<u32>,
    ec_chains: &HashSet<u32>,
    chain_status: &'static str,
    sync_progress_pct: Option<f64>,
) -> TargetDto {
    TargetDto {
        target_id,
        chain_id: target.chain_id,
        node_id: target.node_id,
        disk_index: target.disk_index,
        public_state: components::public_state_str(&target.public_state),
        local_state: components::local_state_str(&target.local_state),
        used_size_bytes: target.used_size,
        disabled: target.disabled,
        disabled_timestamp: target.disabled_timestamp.clone(),
        disabled_persist_timestamp: target.disabled_persist_timestamp.clone(),
        chain_type: chain_type(cr_chains, ec_chains, target.chain_id),
        chain_status,
        sync_progress_pct,
    }
}

// ---------------------------------------------------------------------------
// Chain helpers
// ---------------------------------------------------------------------------

/// Chain rows as shown on the Chains page.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ChainTargetDto {
    pub target_id: u64,
    #[schema(value_type = String)]
    pub public_state: &'static str,
    /// Role in the chain: `HEAD`, `MIDDLE`, `TAIL` or `HEAD+TAIL`.
    #[schema(value_type = String)]
    pub role: &'static str,
    /// Node id from routing info, when the target is known.
    pub node_id: Option<u32>,
    pub disk_index: Option<u32>,
    #[schema(value_type = Option<String>)]
    pub local_state: Option<&'static str>,
    pub used_size_bytes: Option<u64>,
    pub disabled: Option<bool>,
    /// Recovery progress of a `SYNCING` target in `0..=100`; `null` for every
    /// other state.
    pub sync_progress_pct: Option<f64>,
}

/// Target role in a chain, matching the chain visualization on the pages.
pub fn target_role(index: usize, total: usize) -> &'static str {
    components::target_role(index, total)
}

pub fn chain_targets_dto(
    chain: &ChainInfo,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
) -> Vec<ChainTargetDto> {
    let total = chain.targets.len();
    chain
        .targets
        .iter()
        .enumerate()
        .map(|(index, ct)| {
            let target = info.targets.get(&ct.target_id.to_string());
            ChainTargetDto {
                target_id: ct.target_id,
                public_state: components::public_state_str(&ct.public_state),
                role: target_role(index, total),
                node_id: target.and_then(|t| t.node_id),
                disk_index: target.and_then(|t| t.disk_index),
                local_state: target.map(|t| components::local_state_str(&t.local_state)),
                used_size_bytes: target.map(|t| t.used_size),
                disabled: target.map(|t| t.disabled),
                sync_progress_pct: health.target_sync_progress(ct.target_id),
            }
        })
        .collect()
}

/// Derived chain status, identical to the Chains page and the dashboard.
pub fn chain_status(health: &crate::chain_health::ChainHealth, chain: &ChainInfo) -> &'static str {
    health.status(chain)
}

/// Sum of the `usedSize` of every target of a chain (targets missing from
/// routing info are skipped, duplicates are counted once).
pub fn chain_used_size(info: &RoutingInfo, chain: &ChainInfo) -> u64 {
    let mut seen = HashSet::new();
    chain
        .targets
        .iter()
        .filter(|ct| seen.insert(ct.target_id))
        .filter_map(|ct| info.targets.get(&ct.target_id.to_string()))
        .fold(0u64, |acc, t| acc.saturating_add(t.used_size))
}

/// Sum of `usedSize` over the distinct targets of a set of chains.
pub fn chains_used_size(info: &RoutingInfo, chain_ids: &[u32]) -> u64 {
    let mut seen = HashSet::new();
    let mut total = 0u64;
    for chain_id in chain_ids {
        let Some(chain) = info.chains.get(&chain_id.to_string()) else {
            continue;
        };
        for ct in &chain.targets {
            if !seen.insert(ct.target_id) {
                continue;
            }
            if let Some(target) = info.targets.get(&ct.target_id.to_string()) {
                total = total.saturating_add(target.used_size);
            }
        }
    }
    total
}

/// CR / EC chain-id sets derived from every CR↔EC mapping's **latest** CR and
/// EC chain tables (same rule as the Chains and Targets pages).
pub fn cr_ec_chain_sets(info: &RoutingInfo) -> (HashSet<u32>, HashSet<u32>) {
    let mut cr_chains = HashSet::new();
    let mut ec_chains = HashSet::new();
    for mapping in info.cr_ec_mappings.values() {
        if let Some(versions) = info
            .chain_tables
            .get(&mapping.cr_chain_table_id.to_string())
        {
            if let Some(ct) = components::get_latest_chain_table(versions) {
                cr_chains.extend(ct.chains.iter().copied());
            }
        }
        if let Some(versions) = info
            .chain_tables
            .get(&mapping.ec_chain_table_id.to_string())
        {
            if let Some(ct) = components::get_latest_chain_table(versions) {
                ec_chains.extend(ct.chains.iter().copied());
            }
        }
    }
    (cr_chains, ec_chains)
}

/// CR/EC membership label of a single chain (`CR`, `EC`, `CR+EC`, `-`).
pub fn chain_type(
    cr_chains: &HashSet<u32>,
    ec_chains: &HashSet<u32>,
    chain_id: u32,
) -> &'static str {
    match (cr_chains.contains(&chain_id), ec_chains.contains(&chain_id)) {
        (true, true) => "CR+EC",
        (true, false) => "CR",
        (false, true) => "EC",
        (false, false) => "-",
    }
}

/// Latest version of a chain table (numeric max of the version keys).
pub fn latest_chain_table(
    versions: &std::collections::HashMap<String, ChainTable>,
) -> Option<&ChainTable> {
    components::get_latest_chain_table(versions)
}

/// All versions of a chain table, newest first.
pub fn chain_table_versions(
    versions: &std::collections::HashMap<String, ChainTable>,
) -> Vec<&ChainTable> {
    let mut list: Vec<&ChainTable> = versions.values().collect();
    list.sort_by_key(|ct| std::cmp::Reverse(ct.chain_table_version));
    list
}

/// CR / EC chain-table-id sets (ids only, version ignored — as on the Chain
/// Tables page).
pub fn cr_ec_table_ids(info: &RoutingInfo) -> (HashSet<u32>, HashSet<u32>) {
    let mut cr_tables = HashSet::new();
    let mut ec_tables = HashSet::new();
    for mapping in info.cr_ec_mappings.values() {
        cr_tables.insert(mapping.cr_chain_table_id);
        ec_tables.insert(mapping.ec_chain_table_id);
    }
    (cr_tables, ec_tables)
}

// ---------------------------------------------------------------------------
// Numeric helpers
// ---------------------------------------------------------------------------

/// Usage percentage in `0..=100`; 0 when `total` is 0.
pub fn usage_pct(used: u64, total: u64) -> f64 {
    if total == 0 {
        0.0
    } else {
        (used as f64) / (total as f64) * 100.0
    }
}

/// `capacity - free`, saturating at zero (the WebUI's disk usage definition).
pub fn used_bytes(capacity: u64, free: u64) -> u64 {
    capacity.saturating_sub(free)
}

// ---------------------------------------------------------------------------
// Misc
// ---------------------------------------------------------------------------

/// Convert a `ChainTargetInfo` list to the compact `{id,state}` pairs the
/// Chains page embeds.
pub fn compact_targets(targets: &[ChainTargetInfo]) -> Vec<(u64, &'static str)> {
    targets
        .iter()
        .map(|t| (t.target_id, components::public_state_str(&t.public_state)))
        .collect()
}
