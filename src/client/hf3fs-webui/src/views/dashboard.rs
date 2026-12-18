use hf3fs_client::{
    DiskMediaType, NodeStatus, NodeType, PublicTargetState, ReleaseVersion, RoutingInfo,
};

use std::collections::{HashMap, HashSet};

use crate::chain_health::DiskStatusCounts;
use crate::components::{self, LayoutContext};
use crate::meta_config::MetaConfigSnapshot;
use crate::state::{
    summarize_disk_errors, ClusterInfo, DiskErrorSummary, StorageNodeChunkEngineUsage,
    StorageNodeSpaceInfo,
};

#[cfg(test)]
mod tests;

/// Per-cluster summary used by the dashboard table.
pub struct ClusterSummary {
    pub name: String,
    pub has_info: bool,
    storage_version: Option<StorageVersionSummary>,
    pub total_nodes: usize,
    pub node_abnormal: Vec<(String, usize)>,
    /// Nodes whose local status is `CRITICAL` (a disk carries a critical
    /// target).
    pub critical_nodes: usize,
    /// Nodes whose local status is `SYNCING` (a target on the node is syncing;
    /// critical nodes are not counted here).
    pub syncing_nodes: usize,
    pub total_chains: usize,
    pub chain_abnormal: Vec<(String, usize)>,
    pub total_targets: usize,
    pub target_abnormal: Vec<(String, usize)>,
    pub total_capacity: u64,
    pub total_used: u64,
    pub disk_errors: DiskErrorSummary,
    /// Exclusive abnormal-disk counts across the cluster (DAMAGED/OFFLINE/
    /// CRITICAL/SYNCING), shown in the Disks column.
    pub disk_status: DiskStatusCounts,
    /// Disk count of the same universe as the Disks table (spaceInfo samples,
    /// chunk-engine samples and routing targets, including offline disks).
    pub total_disks: usize,
    /// Rendered META config snapshot; supplies the balanced-chain-allocator
    /// thresholds shown as the third Space-cell line.
    pub meta_config: Option<MetaConfigSnapshot>,
    /// Majority disk media type reported by the cluster's storage nodes; used
    /// for the cluster-kind icon with a name-heuristic fallback.
    pub media_kind: Option<DiskMediaType>,
}

struct StorageVersionSummary {
    version: String,
    latest_nodes: usize,
    total_nodes: usize,
}

/// One disk row of the cross-cluster syncing disks table.
#[derive(Debug, Clone, PartialEq)]
pub struct SyncingDisk {
    pub cluster: String,
    pub node_id: u32,
    pub disk_index: u32,
    pub path: String,
    pub capacity: Option<u64>,
    pub free: Option<u64>,
    pub usage_pct: Option<f64>,
    pub progress: Option<f64>,
    pub media_type: DiskMediaType,
    pub manufacturer: String,
    pub firmware: String,
}

/// Within-cluster order for syncing disks: least recovered first, then
/// node_id and disk_index.
fn syncing_disk_order(a: &SyncingDisk, b: &SyncingDisk) -> std::cmp::Ordering {
    a.progress
        .unwrap_or(-1.0)
        .total_cmp(&b.progress.unwrap_or(-1.0))
        .then_with(|| a.node_id.cmp(&b.node_id))
        .then_with(|| a.disk_index.cmp(&b.disk_index))
}

/// Cross-cluster order for the syncing disks table: the configured cluster
/// order of the current view (the `summaries` order shown by the Cluster
/// overview) comes first; clusters missing from `summaries` sort after known
/// ones by cluster name. Rows within a cluster keep `syncing_disk_order`.
fn sort_syncing_disks<'a>(rows: &mut [&'a SyncingDisk], summaries: &[ClusterSummary]) {
    let cluster_rank: HashMap<&str, usize> = summaries
        .iter()
        .enumerate()
        .map(|(rank, summary)| (summary.name.as_str(), rank))
        .collect();
    rows.sort_by(|a, b| {
        let cluster_cmp = match (
            cluster_rank.get(a.cluster.as_str()),
            cluster_rank.get(b.cluster.as_str()),
        ) {
            (Some(a_rank), Some(b_rank)) => a_rank.cmp(b_rank),
            (Some(_), None) => std::cmp::Ordering::Less,
            (None, Some(_)) => std::cmp::Ordering::Greater,
            (None, None) => a.cluster.cmp(&b.cluster),
        };
        cluster_cmp.then_with(|| syncing_disk_order(a, b))
    });
}

/// Collect the disks of one cluster that are currently `SYNCING` for the
/// dashboard's cross-cluster syncing table. The merged disk status is used so
/// DAMAGED/OFFLINE/CRITICAL disks are excluded and the rows match the dashboard
/// Disks column's SYNCING count. Path prefers the spaceInfo sample and falls
/// back to the chunk-engine sample; progress comes from the cached ChainHealth.
/// Rows are ordered within the cluster least recovered first, then by node_id
/// and disk_index.
pub fn build_syncing_disks(
    cluster: &ClusterInfo,
    health: Option<&crate::chain_health::ChainHealth>,
    usage: Option<&HashMap<u32, StorageNodeChunkEngineUsage>>,
    space_info: Option<&HashMap<u32, StorageNodeSpaceInfo>>,
) -> Vec<SyncingDisk> {
    let Some(health) = health else {
        return Vec::new();
    };
    let empty_usage = HashMap::new();
    let usage = usage.unwrap_or(&empty_usage);
    let mut rows: Vec<SyncingDisk> = health
        .syncing_disks()
        .filter_map(|(node_id, disk_index)| {
            let disk = space_info
                .and_then(|space| space.get(&node_id))
                .and_then(|sample| sample.disks.get(disk_index as usize));
            let ce_disk = usage
                .get(&node_id)
                .and_then(|ce| ce.disks.iter().find(|disk| disk.disk_index == disk_index));
            let damaged = ce_disk.is_some_and(|disk| disk.disk_error);
            if health.disk_status(node_id, disk_index, damaged) != "SYNCING" {
                return None;
            }
            let path = disk
                .map(|disk| disk.path.clone())
                .filter(|path| !path.is_empty())
                .or_else(|| {
                    ce_disk
                        .map(|disk| disk.disk_path.clone())
                        .filter(|path| !path.is_empty())
                })
                .unwrap_or_else(|| "-".to_string());
            let capacity = disk.map(|disk| disk.capacity);
            let free = disk.map(|disk| disk.free);
            let usage_pct = capacity.zip(free).and_then(|(cap, free)| {
                (cap > 0).then(|| cap.saturating_sub(free) as f64 / cap as f64 * 100.0)
            });
            let manufacturer = disk
                .map(|disk| disk.manufacturer.clone())
                .unwrap_or_else(|| "-".to_string());
            let firmware = disk
                .map(|disk| disk.firmware.clone())
                .unwrap_or_else(|| "-".to_string());
            let media_type = disk
                .map(|disk| disk.media_type)
                .unwrap_or(DiskMediaType::Unknown);
            Some(SyncingDisk {
                cluster: cluster.name.clone(),
                node_id,
                disk_index,
                path,
                capacity,
                free,
                usage_pct,
                progress: health.disk_sync_progress(node_id, disk_index),
                media_type,
                manufacturer,
                firmware,
            })
        })
        .collect();
    rows.sort_by(syncing_disk_order);
    rows
}

fn storage_version_key(v: &ReleaseVersion) -> (u8, u64, u64, u64, u64, u32) {
    // Follow ReleaseVersion::operator<=> in common/app/AppInfo.cc. For V1,
    // distinguish builds of the same logical release by pipeline and commit.
    if v.major_version == 1 {
        (
            v.major_version,
            v.build_time_in_seconds >> 32,
            u64::from(v.minor_version == 0), // dev sorts after rel on the same date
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

fn summarize_storage_versions(info: &RoutingInfo) -> Option<StorageVersionSummary> {
    let versions = info
        .nodes
        .values()
        .filter(|node| node.node_type == NodeType::Storage)
        .map(|node| &node.app.release_version);
    let latest = versions.clone().max_by_key(|v| storage_version_key(v))?;
    let version = components::format_release_version(latest);
    let total_nodes = versions.clone().count();
    // Match the full version shown on the Nodes page, including pipeline/hash.
    let latest_nodes = versions
        .filter(|v| components::format_release_version(v) == version)
        .count();
    Some(StorageVersionSummary {
        version,
        latest_nodes,
        total_nodes,
    })
}

fn node_state_order(state: &str) -> u8 {
    match state {
        "HEARTBEAT_FAILED" => 0,
        "HEARTBEAT_CONNECTING" => 1,
        "DISABLED" => 2,
        _ => 3,
    }
}

fn target_state_order(state: &str) -> u8 {
    match state {
        // LASTSRV is a special OFFLINE that still holds the last copy: same
        // red severity, ranked above a plain OFFLINE.
        "LASTSRV" => 0,
        "OFFLINE" => 1,
        "INVALID" => 2,
        "SYNCING" => 3,
        "WAITING" => 4,
        _ => 5,
    }
}

fn chain_state_order(state: &str) -> u8 {
    crate::chain_health::status_order(state)
}

fn sorted_counts(
    counts: std::collections::BTreeMap<String, usize>,
    order: fn(&str) -> u8,
) -> Vec<(String, usize)> {
    let mut v: Vec<(String, usize)> = counts.into_iter().collect();
    v.sort_by_key(|(s, _)| order(s.as_str()));
    v
}

/// Number of disks known from the spaceInfo samples, chunk-engine samples and
/// routing targets: the same universe as the Disks table.
fn known_disk_count(
    info: &RoutingInfo,
    space_info: Option<&HashMap<u32, StorageNodeSpaceInfo>>,
    usage: Option<&HashMap<u32, StorageNodeChunkEngineUsage>>,
) -> usize {
    let mut target_disks: HashMap<u32, HashSet<u32>> = HashMap::new();
    for target in info.targets.values() {
        if let (Some(node_id), Some(disk_index)) = (target.node_id, target.disk_index) {
            target_disks.entry(node_id).or_default().insert(disk_index);
        }
    }
    let empty_space = HashMap::new();
    let space_info = space_info.unwrap_or(&empty_space);
    let empty_usage = HashMap::new();
    let usage = usage.unwrap_or(&empty_usage);
    info.nodes
        .iter()
        .filter(|(_, node)| node.node_type == NodeType::Storage)
        .map(|(id, _)| {
            let node_id = id.parse::<u32>().unwrap_or(0);
            let mut disks: HashSet<u32> = HashSet::new();
            if let Some(si) = space_info.get(&node_id) {
                disks.extend(0..si.disks.len() as u32);
            }
            if let Some(ce) = usage.get(&node_id) {
                disks.extend(ce.disks.iter().map(|disk| disk.disk_index));
            }
            if let Some(set) = target_disks.get(&node_id) {
                disks.extend(set.iter().copied());
            }
            disks.len()
        })
        .sum()
}

pub fn build_summary(
    cluster: &ClusterInfo,
    info: Option<&RoutingInfo>,
    health: Option<&crate::chain_health::ChainHealth>,
    usage: Option<&std::collections::HashMap<u32, StorageNodeChunkEngineUsage>>,
    space_info: Option<&std::collections::HashMap<u32, StorageNodeSpaceInfo>>,
    meta_config: Option<&MetaConfigSnapshot>,
) -> ClusterSummary {
    let mut s = ClusterSummary {
        name: cluster.name.clone(),
        has_info: false,
        storage_version: None,
        total_nodes: 0,
        node_abnormal: Vec::new(),
        critical_nodes: 0,
        syncing_nodes: 0,
        total_chains: 0,
        chain_abnormal: Vec::new(),
        total_targets: 0,
        target_abnormal: Vec::new(),
        total_capacity: 0,
        total_used: 0,
        disk_errors: DiskErrorSummary::default(),
        disk_status: DiskStatusCounts::default(),
        total_disks: 0,
        meta_config: meta_config.cloned(),
        media_kind: space_info.and_then(crate::state::space_media_majority),
    };

    let Some(info) = info else {
        return s;
    };
    s.has_info = true;
    s.storage_version = summarize_storage_versions(info);
    s.disk_errors = summarize_disk_errors(info, usage.unwrap_or(&Default::default()));
    s.total_capacity = info
        .nodes
        .iter()
        .filter(|(_, node)| node.node_type == NodeType::Storage)
        .filter_map(|(id, _)| space_info?.get(&id.parse::<u32>().ok()?))
        .flat_map(|si| &si.disks)
        .fold(0u64, |total, disk| total.saturating_add(disk.capacity));

    // Nodes — abnormal = anything other than PRIMARY_MGMTD / HEARTBEAT_CONNECTED.
    let mut node_counts = std::collections::BTreeMap::new();
    for node in info.nodes.values() {
        s.total_nodes += 1;
        if matches!(
            node.status,
            NodeStatus::PrimaryMgmtd | NodeStatus::HeartbeatConnected
        ) {
            continue;
        }
        let state = components::node_status_str(&node.status).to_string();
        *node_counts.entry(state).or_default() += 1;
    }
    s.node_abnormal = sorted_counts(node_counts, node_state_order);

    // Targets — abnormal = anything other than SERVING. Also accumulate used size.
    let mut target_counts = std::collections::BTreeMap::new();
    for target in info.targets.values() {
        s.total_targets += 1;
        s.total_used = s.total_used.saturating_add(target.used_size);
        if target.public_state == PublicTargetState::Serving {
            continue;
        }
        let state = components::public_state_str(&target.public_state).to_string();
        *target_counts.entry(state).or_default() += 1;
    }
    s.target_abnormal = sorted_counts(target_counts, target_state_order);

    // Chains — derive the chain status. The EC-group criticality index is
    // cached with the routing-info snapshot, keeping this loop linear.
    let owned_health;
    let health = match health {
        Some(health) => health,
        None => {
            owned_health = crate::chain_health::ChainHealth::from_routing_info(info);
            &owned_health
        }
    };
    s.critical_nodes = health.critical_node_count();
    s.syncing_nodes = health.syncing_node_count();
    let empty_usage = std::collections::HashMap::new();
    let damaged: std::collections::HashMap<u32, std::collections::HashSet<u32>> = usage
        .unwrap_or(&empty_usage)
        .iter()
        .map(|(&node_id, ce)| {
            (
                node_id,
                ce.disks
                    .iter()
                    .filter(|disk| disk.disk_error)
                    .map(|disk| disk.disk_index)
                    .collect(),
            )
        })
        .filter(|(_, disks): &(u32, std::collections::HashSet<u32>)| !disks.is_empty())
        .collect();
    s.disk_status = health.disk_status_totals(&damaged);
    s.total_disks = known_disk_count(info, space_info, usage);
    let mut chain_counts = std::collections::BTreeMap::new();
    for chain in info.chains.values() {
        s.total_chains += 1;

        let status = health.status(chain);
        if status != "SERVING" {
            *chain_counts.entry(status.to_string()).or_default() += 1;
        }
    }
    s.chain_abnormal = sorted_counts(chain_counts, chain_state_order);

    s
}

fn health_ok(entity: &str) -> String {
    format!(
        r##"<span class="health-ok" title="No abnormal {entity}"><svg class="icon" aria-hidden="true" focusable="false"><use href="#i-check"/></svg></span>"##,
    )
}

/// Small neutral dot used when the column has no usable routing information.
fn health_dot(tone: &str, title: &str) -> String {
    format!(r#"<span class="health-dot is-{tone}" title="{title}"></span>"#)
}

fn unknown_marker() -> String {
    health_dot("unknown", "No routing information available")
}

/// Three-character abbreviation shown inside a status badge. Short labels keep
/// the stacked badge column narrow and aligned; the full state name stays in
/// the tooltip / aria-label.
fn state_abbrev(state: &str) -> String {
    match state {
        // Underscored multi-word states where "first three characters" would be
        // ambiguous or contain an underscore.
        "HEARTBEAT_FAILED" => "HBF".to_string(),
        "HEARTBEAT_CONNECTING" => "HBC".to_string(),
        "IO_FAILED" => "IOF".to_string(),
        // Urgent-but-serving state; "CRI" would read like the CR chain type.
        "CRITICAL" => "CRT".to_string(),
        other => other
            .chars()
            .filter(|c| c.is_ascii_alphanumeric())
            .take(3)
            .collect::<String>()
            .to_ascii_uppercase(),
    }
}

/// Render the abnormal states of one entity column as compact status badges.
///
/// Each badge shows a three-character state abbreviation and the count, preceded
/// by a small severity dot (`.alert-badge::before`), and keeps the original
/// semantic palette (red = failure, orange = urgent/no redundancy left,
/// yellow = transient attention). The full
/// state name is available in the tooltip / aria-label. Badges stack vertically
/// so three abnormal states read as one narrow column instead of widening the
/// table; they link to the pre-filtered list page.
fn render_alerts(cluster_prefix: &str, page: &str, abnormal: &[(String, usize)]) -> String {
    let mut out = String::new();
    for (state, count) in abnormal {
        let color = components::status_color(state);
        let label = components::html_escape(state);
        let abbrev = components::html_escape(&state_abbrev(state));
        out.push_str(&format!(
            r#"<a href="{cluster_prefix}/{page}?fe_status={label}" class="alert-badge {color}" title="{label}" aria-label="{label}: {count}"><span class="alert-state">{abbrev}</span><span class="alert-count">{count}</span></a>"#,
        ));
    }
    out
}

/// Render the cluster's abnormal disk counts as stacked alert badges, one per
/// status, most urgent first.
fn render_disk_status_alerts(cpref: &str, counts: &DiskStatusCounts) -> String {
    let mut out = String::new();
    for (state, count) in [
        ("DAMAGED", counts.damaged),
        ("OFFLINE", counts.offline),
        ("CRITICAL", counts.critical),
        ("SYNCING", counts.syncing),
    ] {
        if count == 0 {
            continue;
        }
        let color = components::status_color(state);
        let abbrev = components::html_escape(&state_abbrev(state));
        out.push_str(&format!(
            r#"<a href="{cpref}/storages?fe_local_status={state}" class="alert-badge {color}" title="{state} disks" aria-label="{state} disks: {count}"><span class="alert-state">{abbrev}</span><span class="alert-count">{count}</span></a>"#,
        ));
    }
    if out.is_empty() {
        health_ok("disks")
    } else {
        out
    }
}

/// Format a `balanced_chain_allocator` ratio (`0.0..=1.0`) as a percentage,
/// trimming trailing zeros so the compact third Space line reads `80%` rather
/// than `80.00%`.
fn threshold_pct(value: f64) -> String {
    let text = format!("{:.2}", value * 100.0);
    let text = text.trim_end_matches('0').trim_end_matches('.');
    format!("{text}%")
}

/// Third Space-cell line: the META config's balanced-chain-allocator disk-space
/// thresholds. A disabled allocator is stated explicitly so a missing value is
/// not mistaken for a rendering failure; an unavailable config snapshot (RPC or
/// render error) renders nothing instead of claiming the allocator is off.
fn render_allocator_thresholds(snapshot: Option<&MetaConfigSnapshot>) -> String {
    let Some(snapshot) = snapshot else {
        return String::new();
    };
    if snapshot.last_error.is_some() {
        return String::new();
    }
    let thresholds = &snapshot.thresholds;
    if !thresholds.enabled {
        return r#"<span class="dash-space-thresholds is-off" title="balanced_chain_allocator is disabled in this cluster's META config">chain allocator off</span>"#.to_string();
    }

    let mut items = String::new();
    let mut states = Vec::new();
    if let Some(low) = thresholds.low.filter(|value| value.is_finite()) {
        let pct = threshold_pct(low);
        states.push(format!("low_threshold {pct} (LOW)"));
        items.push_str(&format!(
            r#"<span class="dash-threshold is-low"><span class="dash-threshold-dot" aria-hidden="true"></span>low {pct}</span>"#
        ));
    }
    if let Some(emergency) = thresholds.emergency.filter(|value| value.is_finite()) {
        let pct = threshold_pct(emergency);
        states.push(format!("emergency_threshold {pct} (EMERGENCY)"));
        items.push_str(&format!(
            r#"<span class="dash-threshold is-emergency"><span class="dash-threshold-dot" aria-hidden="true"></span>emerg {pct}</span>"#
        ));
    }
    if items.is_empty() {
        return String::new();
    }
    let title = format!(
        "META config v{} · server.meta.balanced_chain_allocator: {}",
        snapshot.config_version,
        states.join(", "),
    );
    format!(r#"<span class="dash-space-thresholds" title="{title}">{items}</span>"#)
}

fn render_row(bp: &str, s: &ClusterSummary) -> String {
    let escaped_name = components::html_escape(&s.name);
    let cpref = components::prefixed(bp, &format!("/{escaped_name}"));
    let name_cell = format!(
        r#"{}{}"#,
        components::cluster_kind_icon_for(&s.name, s.media_kind),
        format!(r#"<a href="{cpref}/nodes" class="cluster-name-link">{escaped_name}</a>"#),
    );

    let dash = "\u{2014}".to_string();
    let (nodes, chains, targets, capacity, used) = if s.has_info {
        (
            s.total_nodes.to_string(),
            s.total_chains.to_string(),
            s.total_targets.to_string(),
            components::format_bytes(s.total_capacity),
            components::format_bytes(s.total_used),
        )
    } else {
        (
            dash.clone(),
            dash.clone(),
            dash.clone(),
            dash.clone(),
            dash.clone(),
        )
    };

    let na = || r#"<span class="badge gray dash-ok">N/A</span>"#.to_string();
    let storage_version = if let Some(version) = &s.storage_version {
        let label = components::html_escape(&version.version);
        if version.latest_nodes == version.total_nodes {
            format!(r#"<span class="badge green">{label}</span>"#)
        } else {
            format!(
                r#"<span class="badge yellow">{label} ({}/{})</span>"#,
                version.latest_nodes, version.total_nodes,
            )
        }
    } else {
        na()
    };
    // Each entity cell is a two-column grid: the count (right-aligned) and a
    // fixed-width status area (left-aligned) holding the healthy check or the
    // stacked abnormal-state badges.
    let status = |abnormal: &[(String, usize)], entity: &str, page: &str| -> String {
        if !s.has_info {
            unknown_marker()
        } else if abnormal.is_empty() {
            health_ok(entity)
        } else {
            render_alerts(&cpref, page, abnormal)
        }
    };
    // CRITICAL and SYNCING nodes are derived local statuses (a target on the
    // node is critical / still syncing) and are independent of the heartbeat
    // states above; show each as one more capsule with its count in the same
    // status area, most severe first.
    let node_status = {
        let base = status(&s.node_abnormal, "nodes", "nodes");
        let mut pills = String::new();
        if s.has_info {
            if s.critical_nodes > 0 {
                let count = s.critical_nodes;
                pills.push_str(&format!(
                    r#"<a href="{cpref}/nodes?fe_local_status=CRITICAL" class="alert-badge orange" title="CRITICAL nodes" aria-label="CRITICAL nodes: {count}"><span class="alert-state">CRT</span><span class="alert-count">{count}</span></a>"#,
                ));
            }
            if s.syncing_nodes > 0 {
                let count = s.syncing_nodes;
                let abbrev = state_abbrev("SYNCING");
                pills.push_str(&format!(
                    r#"<a href="{cpref}/nodes?fe_local_status=SYNCING" class="alert-badge yellow" title="SYNCING nodes" aria-label="SYNCING nodes: {count}"><span class="alert-state">{abbrev}</span><span class="alert-count">{count}</span></a>"#,
                ));
            }
        }
        if pills.is_empty() {
            base
        } else if s.node_abnormal.is_empty() {
            pills
        } else {
            format!("{pills}{base}")
        }
    };
    let chain_status = status(&s.chain_abnormal, "chains", "chains");
    let target_status = status(&s.target_abnormal, "targets", "targets");
    let disk_coverage = format!(
        "Reported disks: {} current, {} stale, {} unavailable nodes. Counts include last reported data from stale nodes.",
        s.disk_errors.current_nodes, s.disk_errors.stale_nodes, s.disk_errors.unavailable_nodes,
    );
    let disks = if s.has_info {
        format!(r#"<a href="{cpref}/storages">{}</a>"#, s.total_disks)
    } else {
        dash.clone()
    };
    let disk_status = if !s.has_info {
        unknown_marker()
    } else {
        render_disk_status_alerts(&cpref, &s.disk_status)
    };

    // Usage share of reported capacity: shown under the used-space figure and
    // as the proportional background fill of the Space cell. The fill colour
    // follows the shared disk-usage thresholds.
    let used_pct_value = if s.total_capacity > 0 {
        s.total_used as f64 * 100.0 / s.total_capacity as f64
    } else {
        0.0
    };
    let (used_pct, usage_level) = if s.total_capacity > 0 {
        (
            format!("{used_pct_value:.1}% used"),
            match used_pct_value {
                p if p >= 95.0 => "usage-critical",
                p if p >= 90.0 => "usage-red",
                p if p >= 80.0 => "usage-warning",
                p if p >= 70.0 => "usage-notice",
                _ => "usage-ok",
            },
        )
    } else {
        ("no capacity reported".to_string(), "usage-none")
    };

    // Count (right-aligned) | status area (left-aligned, fixed width). The
    // number of stacked badges is exposed as a class so one/two-badge stacks
    // can breathe vertically while three stay compact.
    let metric = |num: &str, status: &str| {
        let badges = status.matches("alert-badge").count();
        let (metric_class, status_class) = if badges > 0 {
            (
                "dash-metric has-badges",
                format!("dash-status count-{}", badges.min(3)),
            )
        } else {
            ("dash-metric", "dash-status".to_string())
        };
        format!(
            r#"<div class="{metric_class}"><span class="dash-num">{num}</span><span class="{status_class}">{status}</span></div>"#
        )
    };
    // Space cell: capacity, used share and — when routing info is available —
    // the META balanced-chain allocator thresholds as a third, smaller line.
    let allocator_thresholds = if s.has_info {
        render_allocator_thresholds(s.meta_config.as_ref())
    } else {
        String::new()
    };
    let space_cell = format!(
        r#"<div class="dash-space"><strong>{capacity}</strong><span>{used} used · {used_pct}</span>{allocator_thresholds}</div>"#,
    );

    format!(
        r#"<tr>
  <td>{name_cell}</td>
  <td>{nodes_cell}</td>
  <td>{chains_cell}</td>
  <td>{targets_cell}</td>
  <td title="{disk_coverage}">{disks_cell}</td>
  <td class="dash-space-cell {usage_level}" style="--used: {used_pct_value:.1}%"><span class="dash-space-bar" aria-hidden="true"></span>{space_cell}</td>
  <td>{storage_version}</td>
</tr>"#,
        nodes_cell = metric(&nodes, &node_status),
        chains_cell = metric(&chains, &chain_status),
        targets_cell = metric(&targets, &target_status),
        disks_cell = metric(&disks, &disk_status),
    )
}

/// Escape a JSON document for direct embedding in an inline `<script>` literal.
fn script_json(value: &serde_json::Value) -> String {
    value
        .to_string()
        .replace('<', "\\u003c")
        .replace('>', "\\u003e")
        .replace('&', "\\u0026")
        .replace('\u{2028}', "\\u2028")
        .replace('\u{2029}', "\\u2029")
}

/// Render the cross-cluster syncing disks section. Rows follow the dashboard's
/// configured cluster order (`summaries` order) and, within each cluster, are
/// ordered least recovered first; they link into each row's own cluster via the
/// table engine's `prefix_field` support.
fn render_syncing_disks_section(
    ctx: &LayoutContext,
    disks: &[SyncingDisk],
    summaries: &[ClusterSummary],
) -> String {
    if disks.is_empty() {
        return String::new();
    }
    let mut sorted: Vec<&SyncingDisk> = disks.iter().collect();
    sort_syncing_disks(&mut sorted, summaries);

    let rows: Vec<serde_json::Value> = sorted
        .iter()
        .map(|disk| {
            let cluster_prefix = components::prefixed(ctx.base_path, &format!("/{}", disk.cluster));
            let cluster_url = components::prefixed(
                ctx.base_path,
                &format!("/{}/storages?fe_local_status=SYNCING", disk.cluster),
            );
            serde_json::json!({
                "cluster": disk.cluster.as_str(),
                "cluster_prefix": cluster_prefix,
                "cluster_url": cluster_url,
                "node_id": disk.node_id,
                "disk_index": disk.disk_index,
                "media_type": components::disk_media_str(disk.media_type),
                "path": disk.path.as_str(),
                "capacity": disk.capacity,
                "free": disk.free,
                "usage_pct": disk.usage_pct,
                "local_status": "SYNCING",
                "local_status_progress": disk.progress,
                "manufacturer": disk.manufacturer.as_str(),
                "firmware": disk.firmware.as_str(),
            })
        })
        .collect();
    let columns = serde_json::json!([
        {"key": "cluster", "label": "Cluster", "type": "link", "href_field": "cluster_url"},
        {"key": "node_id", "label": "Node ID", "type": "link", "entity": "nodes", "prefix_field": "cluster_prefix"},
        {"key": "disk_index", "label": "Disk #", "type": "disklink", "prefix_field": "cluster_prefix"},
        {"key": "path", "label": "Path", "type": "text"},
        {"key": "capacity", "label": "Capacity", "type": "bytes"},
        {"key": "free", "label": "Free", "type": "bytes"},
        {"key": "usage_pct", "label": "Usage", "type": "bar"},
        {"key": "local_status", "label": "Status", "type": "enum", "values": ["OK", "SYNCING", "CRITICAL", "OFFLINE", "DAMAGED"], "progress_key": "local_status_progress"},
        {"key": "manufacturer", "label": "Manufacturer", "type": "text", "media_key": "media_type"},
        {"key": "firmware", "label": "Firmware", "type": "text"}
    ]);
    let table = serde_json::json!({
        "columns": columns,
        "rows": rows,
        "cluster_prefix": "",
        "table_id": "dashboard_syncing_disks",
        "defaultPerPage": 20,
    });
    let table_json = script_json(&table);
    let count_label = match disks.len() {
        1 => "1 syncing disk".to_string(),
        count => format!("{count} syncing disks"),
    };
    format!(
        r#"<div class="section-header">
  <h3>Syncing disks</h3>
  <span class="count" title="Disks whose merged status is SYNCING (damaged, offline and critical disks are excluded). Progress is byte-weighted recovery progress.">{count_label}</span>
</div>
<script>window.__CT_SYNCING_DISKS__={table_json};</script>
<div id="ct-syncing-disks" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>"#
    )
}

pub fn page(
    ctx: &LayoutContext,
    summaries: &[ClusterSummary],
    syncing_disks: &[SyncingDisk],
    view: &str,
) -> String {
    let base_url = components::prefixed(ctx.base_path, "/dashboard");
    let escaped_base_url = components::html_escape(&base_url);

    // Prod / Test selector (defaults to prod), rendered in the topbar.
    let prod_selected = if view == "test" { "" } else { " selected" };
    let test_selected = if view == "test" { " selected" } else { "" };
    let selector = format!(
        r#"<span class="info-item">Cluster Type:</span>
  <select class="cluster-select" onchange="window.location.href=this.value">
    <option value="{escaped_base_url}"{prod_selected}>Prod</option>
    <option value="{escaped_base_url}?view=test"{test_selected}>Test</option>
  </select>"#,
    );

    let mut rows = String::new();
    for s in summaries {
        rows.push_str(&render_row(ctx.base_path, s));
    }

    let empty_note = if summaries.is_empty() {
        r#"<div class="error-box">No clusters found for this view.</div>"#
    } else {
        ""
    };

    let content = format!(
        r#"<div class="dash-table-head">
  <h2>Cluster overview</h2>
  <span class="count">Hover a status badge or an allocator threshold for details; badges link to the filtered list page</span>
</div>
<table class="cluster-table responsive-cards">
<thead><tr>
  <th>Cluster</th>
  <th>Nodes</th>
  <th>Chains</th>
  <th>Targets</th>
  <th>Disks</th>
  <th>Space</th>
  <th>Storage Version</th>
</tr></thead>
<tbody>
{rows}</tbody>
</table>
{empty_note}
{syncing_section}"#,
        syncing_section = render_syncing_disks_section(ctx, syncing_disks, summaries),
    );

    let ctx = LayoutContext {
        topbar_extra: Some(selector),
        ..ctx.clone()
    };
    components::layout(&ctx, &content)
}
