//! Derived chain health status, including the urgent `CRITICAL` state.
//!
//! Besides the target-only states (`SERVING`, `SYNCING`, `UNAVAILABLE`,
//! `PARTIAL`) a chain can be `CRITICAL` or `UNSERVICEABLE`:
//!
//! * `CRITICAL`: it still serves, but with no redundancy left. A chain with
//!   several targets has exactly one SERVING target left, or its EC group has
//!   exactly `data_fragments` serving chains, one more loss makes the group
//!   unserviceable. A chain whose remaining non-serving replica is still syncing
//!   keeps the `SYNCING` status, but its last SERVING target is critical.
//! * `UNSERVICEABLE`: an EC group has fewer than `data_fragments` serving
//!   chains, so reads cannot be reconstructed from the group at all. It sits
//!   between `UNAVAILABLE` (this chain has no serving target) and `CRITICAL`
//!   (the group can still serve).
//!
//! The same snapshot also propagates critical targets to physical resources.
//! A target is critical when it is the last SERVING target of a multi-target
//! chain (even when the chain status stays `SYNCING` because the other replicas
//! are syncing), or when it is a SERVING target of a `CRITICAL`/`UNSERVICEABLE`
//! chain. A critical target's disk is a critical disk, and a node with any
//! critical disk is a critical node (a critical target whose disk is unknown
//! counts for the node too). A failed or syncing replica holds no serving copy,
//! so its disk and node are not marked: losing them does not make the chain
//! unserviceable.
//!
//! Every node also gets a derived local status from the targets placed on it:
//! `CRITICAL` when it carries a critical target, `SYNCING` when at least one of
//! its targets is syncing, and `OK` otherwise. Critical wins over syncing, so a
//! node that is both is reported as `CRITICAL` only.
//!
//! Disk tables use a status that also covers the physical failure cases:
//! `DAMAGED` (chunk-engine disk-error flag set), `OFFLINE` (every target on the
//! disk is offline), or `CRITICAL`/`SYNCING`/`OK` from the target-derived disk
//! state. The states are ranked in that order.
//!
//! The EC rule needs group-wide bookkeeping, so [`ChainHealth`] precomputes the
//! critical EC chains once per routing-info snapshot and classifies single
//! chains in O(1). The scan visits each EC chain table once (instead of
//! rescanning a group for every chain) and reuses one key buffer for the
//! id → chain lookups so it stays cheap on large clusters.

use hf3fs_client::{ChainInfo, CrEcMappingInfo, PublicTargetState, RoutingInfo};
use std::collections::{HashMap, HashSet};
use std::fmt::Write as _;

/// Per-snapshot index used to derive chain status.
#[derive(Default)]
pub struct ChainHealth {
    /// EC chains belonging to a group that is exactly at the read threshold.
    critical_ec_chains: HashSet<u32>,
    /// EC chains belonging to a group below the read threshold: unserviceable.
    unserviceable_ec_chains: HashSet<u32>,
    /// EC chain ids, built only when a multi-target chain could match the
    /// non-EC target rule (keeps the common case allocation-free).
    ec_chain_ids: HashSet<u32>,
    /// `(node_id, disk_index)` disks carrying a critical target.
    critical_disks: HashSet<(u32, u32)>,
    /// Nodes with at least one critical disk (or a critical target with no
    /// disk info).
    critical_nodes: HashSet<u32>,
    /// Nodes with at least one target in the `SYNCING` public state. May
    /// overlap `critical_nodes`; the local status resolves the overlap in favour
    /// of `CRITICAL`.
    syncing_nodes: HashSet<u32>,
    /// `(node_id, disk_index)` disks with at least one target in the `SYNCING`
    /// public state. May overlap `critical_disks`.
    syncing_disks: HashSet<(u32, u32)>,
    /// Recovery progress in `0..=100` of every `SYNCING` target with a usable
    /// reference size (see [`Self::target_sync_progress`]).
    syncing_target_progress: HashMap<u64, f64>,
    /// Byte-weighted recovery progress in `0..=100` of a `(node_id,
    /// disk_index)` disk: its current used bytes over its final expected bytes
    /// (see [`Self::disk_sync_progress`]).
    syncing_disk_progress: HashMap<(u32, u32), f64>,
    /// `(node_id, disk_index)` disks whose every target is `OFFLINE`
    /// (`LASTSRV` counts as offline). Disks without targets are not offline.
    offline_disks: HashSet<(u32, u32)>,
}

/// Exclusive counts of abnormal disk statuses, each disk counted once with
/// the merged `disk_status` priority (`DAMAGED` > `OFFLINE` > `CRITICAL` >
/// `SYNCING`).
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct DiskStatusCounts {
    pub damaged: usize,
    pub offline: usize,
    pub critical: usize,
    pub syncing: usize,
}

/// Per-`(node_id, disk_index)` bookkeeping during the syncing/offline pass.
#[derive(Default)]
struct DiskTotals {
    /// Number of targets on the disk.
    targets: usize,
    /// Number of targets in the OFFLINE (`LASTSRV` included) state.
    offline: usize,
    /// Sum of the current used sizes of every target on the disk.
    completed_bytes: u64,
    /// Sum of the targets' final used sizes: the current used size for a
    /// non-syncing target, and the reference replica size for a syncing one.
    expected_bytes: u64,
}

impl ChainHealth {
    /// Precompute the EC-group part of the status derivation for one routing-info
    /// snapshot. This is O(number of EC chains), independent of how many chains
    /// a caller then classifies.
    pub fn from_routing_info(info: &RoutingInfo) -> Self {
        let mut critical_ec_chains: HashSet<u32> = HashSet::new();
        let mut unserviceable_ec_chains: HashSet<u32> = HashSet::new();
        if !info.cr_ec_mappings.is_empty() {
            let mut key = String::new();
            for mapping in info.cr_ec_mappings.values() {
                let Some((ec_per_group, ec_chains)) = ec_group_layout(info, mapping) else {
                    continue;
                };
                let threshold = mapping.encoding_args.data_fragments as usize;
                for group in ec_chains.chunks(ec_per_group) {
                    let serving = group
                        .iter()
                        .filter(|chain_id| {
                            chain_by_id(info, **chain_id, &mut key).is_some_and(fully_serving)
                        })
                        .count();
                    if serving < threshold {
                        unserviceable_ec_chains.extend(group.iter().copied());
                    } else if serving == threshold {
                        critical_ec_chains.extend(group.iter().copied());
                    }
                }
            }
        }

        // EC chains are single-target by construction, so the (potentially large)
        // EC id set is only required when a multi-target chain with one SERVING
        // target actually exists in this snapshot.
        let ec_chain_ids = if info
            .chains
            .values()
            .any(|chain| chain.targets.len() > 1 && serving_targets(chain) == 1)
        {
            let mut ids = HashSet::new();
            for mapping in info.cr_ec_mappings.values() {
                if let Some(table) = ec_chain_table(info, mapping) {
                    ids.extend(table.chains.iter().copied());
                }
            }
            ids
        } else {
            HashSet::new()
        };

        // Propagate critical targets down to the physical resources. Only
        // urgent chains and the last serving replica of a chain are inspected,
        // so this is cheap relative to the EC scan above.
        //
        // A target is critical when its chain is CRITICAL/UNSERVICEABLE, or
        // when it is the only SERVING target of a multi-target chain: losing it
        // makes the chain unavailable even if the chain itself only reports
        // SYNCING because the other replicas are still syncing. Failed or
        // syncing replicas hold no serving copy, so their disks/nodes are not
        // marked.
        let mut critical_disks: HashSet<(u32, u32)> = HashSet::new();
        let mut critical_nodes: HashSet<u32> = HashSet::new();
        let mut target_key = String::new();
        for chain in info.chains.values() {
            let status = classify(
                chain,
                &critical_ec_chains,
                &unserviceable_ec_chains,
                &ec_chain_ids,
            );
            let urgent_chain = matches!(status, "CRITICAL" | "UNSERVICEABLE");
            let last_serving = chain.targets.len() > 1
                && serving_targets(chain) == 1
                && !ec_chain_ids.contains(&chain.chain_id);
            if !urgent_chain && !last_serving {
                continue;
            }
            for chain_target in &chain.targets {
                if chain_target.public_state != PublicTargetState::Serving {
                    continue;
                }
                target_key.clear();
                let _ = write!(target_key, "{}", chain_target.target_id);
                let Some(target) = info.targets.get(target_key.as_str()) else {
                    continue;
                };
                if let Some(node_id) = target.node_id {
                    critical_nodes.insert(node_id);
                    if let Some(disk_index) = target.disk_index {
                        critical_disks.insert((node_id, disk_index));
                    }
                }
            }
        }

        // Nodes/disks carrying a target that is still recovering. This reads
        // the chain target states, the same source as the critical propagation
        // above, and records the node and disk of every target of the chain.
        let mut syncing_nodes: HashSet<u32> = HashSet::new();
        let mut syncing_disks: HashSet<(u32, u32)> = HashSet::new();
        // A syncing replica's recovery progress is its own used size relative to
        // the chain replica it is catching up with: normally the largest SERVING
        // replica in the chain.
        let mut syncing_target_progress: HashMap<u64, f64> = HashMap::new();
        // Per-disk target counts (offline rule) and byte totals (disk recovery
        // progress). A disk is offline when every target on it is offline (a
        // `LASTSRV` target is a special OFFLINE).
        let mut disk_totals: HashMap<(u32, u32), DiskTotals> = HashMap::new();
        for chain in info.chains.values() {
            // Only chains that actually contain a syncing target pay for the
            // reference-size lookup below.
            let has_syncing = chain
                .targets
                .iter()
                .any(|target| target.public_state == PublicTargetState::Syncing);
            let reference_used_size = if has_syncing {
                let mut largest_used = |serving_only: bool| {
                    chain
                        .targets
                        .iter()
                        .filter(|target| {
                            !serving_only || target.public_state == PublicTargetState::Serving
                        })
                        .filter(|target| target.public_state != PublicTargetState::Syncing)
                        .filter_map(|target| {
                            target_key.clear();
                            let _ = write!(target_key, "{}", target.target_id);
                            info.targets.get(target_key.as_str())
                        })
                        .map(|target| target.used_size)
                        .max()
                };
                largest_used(true).or_else(|| largest_used(false))
            } else {
                None
            };
            for chain_target in &chain.targets {
                target_key.clear();
                let _ = write!(target_key, "{}", chain_target.target_id);
                let Some(target) = info.targets.get(target_key.as_str()) else {
                    continue;
                };
                // Recovery progress only needs the used sizes, so it is
                // recorded before the node/disk requirement below.
                if chain_target.public_state == PublicTargetState::Syncing {
                    if let Some(reference_used_size) = reference_used_size {
                        // A zero used size means the replica copied nothing yet
                        // and an empty reference means there is no target size
                        // to measure against; both keep the plain SYNCING badge
                        // instead of being treated as complete (100%).
                        if target.used_size > 0 && reference_used_size > 0 {
                            let progress = sync_progress_pct(target.used_size, reference_used_size);
                            syncing_target_progress.insert(target.target_id, progress);
                        }
                    }
                }
                let Some(node_id) = target.node_id else {
                    continue;
                };
                let syncing = chain_target.public_state == PublicTargetState::Syncing;
                if syncing {
                    syncing_nodes.insert(node_id);
                }
                let Some(disk_index) = target.disk_index else {
                    continue;
                };
                if syncing {
                    syncing_disks.insert((node_id, disk_index));
                }
                let totals = disk_totals.entry((node_id, disk_index)).or_default();
                totals.targets += 1;
                if matches!(
                    chain_target.public_state,
                    PublicTargetState::Offline | PublicTargetState::Lastsrv
                ) {
                    totals.offline += 1;
                }
                // A syncing target counts its current bytes as done and its
                // reference replica size as the final size. Every other target
                // contributes its current size to both sums (a serving target
                // is already at its final size; a non-serving one is not part
                // of the recovery work). A chain that finishes syncing
                // therefore stays in the denominator and the disk percentage
                // does not jump when one chain completes.
                totals.completed_bytes += target.used_size;
                totals.expected_bytes += if syncing {
                    reference_used_size.unwrap_or(target.used_size)
                } else {
                    target.used_size
                };
            }
        }
        let offline_disks: HashSet<(u32, u32)> = disk_totals
            .iter()
            .filter(|(_, totals)| totals.targets > 0 && totals.targets == totals.offline)
            .map(|(disk, _)| *disk)
            .collect();
        let syncing_disk_progress: HashMap<(u32, u32), f64> = disk_totals
            .iter()
            .filter(|(disk, totals)| syncing_disks.contains(disk) && totals.expected_bytes > 0)
            .map(|(disk, totals)| {
                (
                    *disk,
                    sync_progress_pct(totals.completed_bytes, totals.expected_bytes),
                )
            })
            .collect();

        Self {
            critical_ec_chains,
            unserviceable_ec_chains,
            ec_chain_ids,
            critical_disks,
            critical_nodes,
            syncing_nodes,
            syncing_disks,
            syncing_target_progress,
            syncing_disk_progress,
            offline_disks,
        }
    }

    /// Classify a chain, using the precomputed EC-group information.
    pub fn status(&self, chain: &ChainInfo) -> &'static str {
        classify(
            chain,
            &self.critical_ec_chains,
            &self.unserviceable_ec_chains,
            &self.ec_chain_ids,
        )
    }

    /// Whether `(node_id, disk_index)` carries a critical target.
    pub fn is_critical_disk(&self, node_id: u32, disk_index: u32) -> bool {
        self.critical_disks.contains(&(node_id, disk_index))
    }

    /// Whether the node has at least one critical disk.
    pub fn is_critical_node(&self, node_id: u32) -> bool {
        self.critical_nodes.contains(&node_id)
    }

    /// Number of nodes in the `CRITICAL` resource state.
    pub fn critical_node_count(&self) -> usize {
        self.critical_nodes.len()
    }

    /// Derived local status of a node: `CRITICAL` when a target on it is
    /// critical, `SYNCING` when one of its targets is syncing, `OK` otherwise.
    /// `CRITICAL` wins over `SYNCING`.
    pub fn node_local_status(&self, node_id: u32) -> &'static str {
        if self.critical_nodes.contains(&node_id) {
            "CRITICAL"
        } else if self.syncing_nodes.contains(&node_id) {
            "SYNCING"
        } else {
            "OK"
        }
    }

    /// Number of nodes whose local status is `SYNCING` (critical nodes are
    /// excluded: their local status is `CRITICAL`).
    pub fn syncing_node_count(&self) -> usize {
        self.syncing_nodes
            .iter()
            .filter(|node_id| !self.critical_nodes.contains(node_id))
            .count()
    }

    /// Derived local status of a disk: `CRITICAL` when a target on it is
    /// critical, `SYNCING` when one of its targets is syncing, `OK` otherwise.
    /// `CRITICAL` wins over `SYNCING`.
    pub fn disk_local_status(&self, node_id: u32, disk_index: u32) -> &'static str {
        if self.critical_disks.contains(&(node_id, disk_index)) {
            "CRITICAL"
        } else if self.syncing_disks.contains(&(node_id, disk_index)) {
            "SYNCING"
        } else {
            "OK"
        }
    }

    /// Recovery progress of a `SYNCING` target in `0..=100`: its used size
    /// relative to the chain's largest replica it is catching up with. `None`
    /// for targets that are not syncing, are unknown, or whose chain has no
    /// usable reference size.
    pub fn target_sync_progress(&self, target_id: u64) -> Option<f64> {
        self.syncing_target_progress.get(&target_id).copied()
    }

    /// Byte-weighted recovery progress of a `SYNCING` disk in `0..=100`: the
    /// disk's current used bytes divided by its final expected bytes, where a
    /// syncing target expects its reference replica's size. Completed targets
    /// stay in both sums, so a chain finishing syncing does not make the disk
    /// percentage jump. `None` for disks that are not syncing or whose expected
    /// bytes are zero.
    pub fn disk_sync_progress(&self, node_id: u32, disk_index: u32) -> Option<f64> {
        self.syncing_disk_progress
            .get(&(node_id, disk_index))
            .copied()
    }

    /// Iterate the `(node_id, disk_index)` disks carrying at least one target in
    /// the `SYNCING` public state. Unlike [`Self::disk_status_counts_by_node`],
    /// this is the raw syncing set: a disk that is also damaged, offline or
    /// critical keeps its higher-priority merged status, so callers that only
    /// want `SYNCING` disks must filter with [`Self::disk_status`].
    pub fn syncing_disks(&self) -> impl Iterator<Item = (u32, u32)> + '_ {
        self.syncing_disks
            .iter()
            .map(|&(node_id, disk_index)| (node_id, disk_index))
    }

    /// Whether every target on the disk is offline (no serving or recovering
    /// target left). Disks without targets are not offline.
    pub fn is_offline_disk(&self, node_id: u32, disk_index: u32) -> bool {
        self.offline_disks.contains(&(node_id, disk_index))
    }

    /// Derived disk status used by the disk tables, merging the chunk-engine
    /// damage flag into the target-derived state: `DAMAGED` when the disk I/O
    /// failure flag is set, else `OFFLINE` when every target is offline, else
    /// `CRITICAL`/`SYNCING`/`OK`.
    pub fn disk_status(&self, node_id: u32, disk_index: u32, damaged: bool) -> &'static str {
        if damaged {
            "DAMAGED"
        } else if self.is_offline_disk(node_id, disk_index) {
            "OFFLINE"
        } else {
            self.disk_local_status(node_id, disk_index)
        }
    }

    /// Exclusive abnormal-disk counts for every node, with the chunk-engine
    /// damage sets joined in (`damaged` maps a node id to the disk indexes that
    /// carry the disk-error flag). Each disk is counted once by the
    /// `disk_status` priority.
    pub fn disk_status_counts_by_node(
        &self,
        damaged: &HashMap<u32, HashSet<u32>>,
    ) -> HashMap<u32, DiskStatusCounts> {
        let mut counts: HashMap<u32, DiskStatusCounts> = HashMap::new();
        for (&node_id, disks) in damaged {
            counts.entry(node_id).or_default().damaged += disks.len();
        }
        for &(node_id, disk_index) in &self.offline_disks {
            if damaged
                .get(&node_id)
                .is_some_and(|disks| disks.contains(&disk_index))
            {
                continue;
            }
            counts.entry(node_id).or_default().offline += 1;
        }
        for &(node_id, disk_index) in &self.critical_disks {
            if damaged
                .get(&node_id)
                .is_some_and(|disks| disks.contains(&disk_index))
                || self.offline_disks.contains(&(node_id, disk_index))
            {
                continue;
            }
            counts.entry(node_id).or_default().critical += 1;
        }
        for &(node_id, disk_index) in &self.syncing_disks {
            if damaged
                .get(&node_id)
                .is_some_and(|disks| disks.contains(&disk_index))
                || self.offline_disks.contains(&(node_id, disk_index))
                || self.critical_disks.contains(&(node_id, disk_index))
            {
                continue;
            }
            counts.entry(node_id).or_default().syncing += 1;
        }
        counts
    }

    /// Cluster-wide exclusive abnormal-disk counts (see
    /// [`Self::disk_status_counts_by_node`]).
    pub fn disk_status_totals(&self, damaged: &HashMap<u32, HashSet<u32>>) -> DiskStatusCounts {
        let mut totals = DiskStatusCounts::default();
        for counts in self.disk_status_counts_by_node(damaged).values() {
            totals.damaged += counts.damaged;
            totals.offline += counts.offline;
            totals.critical += counts.critical;
            totals.syncing += counts.syncing;
        }
        totals
    }

    /// Number of critical disks on a node.
    pub fn critical_disk_count(&self, node_id: u32) -> usize {
        self.critical_disks
            .iter()
            .filter(|(node, _)| *node == node_id)
            .count()
    }
}

/// Classify one chain given the precomputed EC-group sets.
fn classify(
    chain: &ChainInfo,
    critical_ec_chains: &HashSet<u32>,
    unserviceable_ec_chains: &HashSet<u32>,
    ec_chain_ids: &HashSet<u32>,
) -> &'static str {
    let n = chain.targets.len();
    let serving = serving_targets(chain);
    if n > 0 && serving == 0 {
        return "UNAVAILABLE";
    }
    // A syncing target means recovery is in progress; the chain itself stays
    // SYNCING even when only one target is serving. That last serving target is
    // still critical (the disk/node propagation marks it), but the chain-level
    // status is SYNCING.
    if chain
        .targets
        .iter()
        .any(|target| target.public_state == PublicTargetState::Syncing)
    {
        return "SYNCING";
    }
    // One remaining serving target on a non-EC chain: no redundancy left.
    // This would otherwise be reported as PARTIAL.
    if n > 1 && serving == 1 && !ec_chain_ids.contains(&chain.chain_id) {
        return "CRITICAL";
    }
    // EC group below the reconstruction threshold: the group cannot serve.
    if unserviceable_ec_chains.contains(&chain.chain_id) {
        return "UNSERVICEABLE";
    }
    if critical_ec_chains.contains(&chain.chain_id) {
        return "CRITICAL";
    }
    if serving == n {
        return "SERVING";
    }
    "PARTIAL"
}

/// Target-only classification, ignoring EC-group information. Used as the base
/// state and wherever a chain's own replicas are what matters (e.g. mapping
/// lane health counts).
pub fn base_status(chain: &ChainInfo) -> &'static str {
    let n = chain.targets.len();
    let mut serving = 0usize;
    let mut syncing = 0usize;
    for target in &chain.targets {
        match target.public_state {
            PublicTargetState::Serving => serving += 1,
            PublicTargetState::Syncing => syncing += 1,
            _ => {}
        }
    }
    if syncing > 0 {
        "SYNCING"
    } else if serving == n {
        "SERVING"
    } else if serving == 0 {
        "UNAVAILABLE"
    } else {
        "PARTIAL"
    }
}

/// Number of targets in public state SERVING.
pub fn serving_targets(chain: &ChainInfo) -> usize {
    chain
        .targets
        .iter()
        .filter(|target| target.public_state == PublicTargetState::Serving)
        .count()
}

/// Recovery percentage from completed bytes and the expected total bytes.
/// Callers skip rows without a measurable size (zero completed or zero expected
/// bytes); the 100% fallback here only keeps the division defined.
fn sync_progress_pct(completed_bytes: u64, expected_bytes: u64) -> f64 {
    if expected_bytes == 0 {
        return 100.0;
    }
    (completed_bytes as f64 / expected_bytes as f64 * 100.0).clamp(0.0, 100.0)
}

/// Whether every target of the chain is SERVING (and the chain has targets).
fn fully_serving(chain: &ChainInfo) -> bool {
    !chain.targets.is_empty() && serving_targets(chain) == chain.targets.len()
}

/// Status severity order used by every list: hard failures first, then chains
/// without redundancy left, then transient states, healthy chains last.
pub fn status_order(status: &str) -> u8 {
    match status {
        "UNAVAILABLE" => 0,
        "UNSERVICEABLE" => 1,
        "CRITICAL" => 2,
        "SYNCING" => 3,
        "PARTIAL" => 4,
        _ => 5, // SERVING
    }
}

/// Chain table pinned by a mapping, falling back to the newest loaded version
/// when the exact version is missing.
fn chain_table<'a>(
    info: &'a RoutingInfo,
    chain_table_id: u32,
    version: u32,
) -> Option<&'a hf3fs_client::ChainTable> {
    let versions = info.chain_tables.get(&chain_table_id.to_string())?;
    versions
        .get(&version.to_string())
        .or_else(|| crate::components::get_latest_chain_table(versions))
}

fn ec_chain_table<'a>(
    info: &'a RoutingInfo,
    mapping: &CrEcMappingInfo,
) -> Option<&'a hf3fs_client::ChainTable> {
    chain_table(
        info,
        mapping.ec_chain_table_id,
        mapping.ec_chain_table_version,
    )
}

/// EC chains per group for a mapping, or `None` when the mapping cannot be laid
/// out (no EC table, empty tables, or fewer EC chains than groups).
fn ec_group_layout<'a>(
    info: &'a RoutingInfo,
    mapping: &CrEcMappingInfo,
) -> Option<(usize, &'a [u32])> {
    let ec_chains = &ec_chain_table(info, mapping)?.chains;
    if ec_chains.is_empty() {
        return None;
    }
    let expected = mapping.encoding_args.data_fragments as usize
        + mapping.encoding_args.parity_fragments as usize;
    let per_group = match chain_table(
        info,
        mapping.cr_chain_table_id,
        mapping.cr_chain_table_version,
    ) {
        Some(cr_table) => {
            let cr_group_size = mapping.cr_group_size.max(1) as usize;
            let num_groups = cr_table.chains.len().div_ceil(cr_group_size);
            if num_groups == 0 || ec_chains.len() < num_groups {
                return None;
            }
            if expected > 0 && expected * num_groups == ec_chains.len() {
                expected
            } else {
                ec_chains.len() / num_groups
            }
        }
        None if expected > 0 => expected,
        None => return None,
    };
    (per_group > 0).then_some((per_group, ec_chains.as_slice()))
}

/// Look up a chain by numeric id without allocating a fresh key per call.
fn chain_by_id<'a>(
    info: &'a RoutingInfo,
    chain_id: u32,
    key: &mut String,
) -> Option<&'a ChainInfo> {
    key.clear();
    let _ = write!(key, "{chain_id}");
    info.chains.get(key.as_str())
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{ChainTable, ChainTargetInfo, EncodingArgs};
    use std::collections::HashMap;

    fn target(state: PublicTargetState) -> ChainTargetInfo {
        ChainTargetInfo {
            target_id: 0,
            public_state: state,
        }
    }

    fn chain(id: u32, states: &[PublicTargetState]) -> ChainInfo {
        ChainInfo {
            chain_id: id,
            targets: states.iter().map(|s| target(*s)).collect(),
            ..Default::default()
        }
    }

    /// d=2, p=1: an EC group of three chains (200, 201, 202).
    fn snapshot(states_ec: &[PublicTargetState]) -> RoutingInfo {
        let cr = ChainTable {
            chain_table_id: 10,
            chain_table_version: 1,
            chains: vec![100, 101, 102],
            ..Default::default()
        };
        let ec = ChainTable {
            chain_table_id: 20,
            chain_table_version: 1,
            chains: vec![200, 201, 202],
            ..Default::default()
        };
        let mut chains = HashMap::new();
        for id in [100, 101, 102] {
            chains.insert(
                id.to_string(),
                chain(
                    id,
                    &[PublicTargetState::Serving, PublicTargetState::Serving],
                ),
            );
        }
        for (index, id) in [200u32, 201, 202].iter().enumerate() {
            chains.insert(id.to_string(), chain(*id, &[states_ec[index]]));
        }
        let mappings = HashMap::from([(
            "0".to_string(),
            CrEcMappingInfo {
                cr_ec_mapping_id: 0,
                cr_chain_table_id: 10,
                cr_chain_table_version: 1,
                ec_chain_table_id: 20,
                ec_chain_table_version: 1,
                cr_group_size: 3,
                encoding_args: EncodingArgs {
                    data_fragments: 2,
                    parity_fragments: 1,
                    ..Default::default()
                },
            },
        )]);
        RoutingInfo {
            chains,
            chain_tables: HashMap::from([
                ("10".to_string(), HashMap::from([("1".to_string(), cr)])),
                ("20".to_string(), HashMap::from([("1".to_string(), ec)])),
            ]),
            cr_ec_mappings: mappings,
            ..Default::default()
        }
    }

    fn status_of(info: &RoutingInfo, chain_id: u32) -> &'static str {
        let health = ChainHealth::from_routing_info(info);
        health.status(&info.chains[&chain_id.to_string()])
    }

    #[test]
    fn target_rules_match_the_existing_states() {
        let info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        assert_eq!(status_of(&info, 100), "SERVING", "both targets serving");

        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[PublicTargetState::Syncing, PublicTargetState::Serving],
            ),
        );
        assert_eq!(
            status_of(&info, 100),
            "SYNCING",
            "a syncing replica keeps the chain itself in SYNCING, even when only one target serves"
        );

        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[PublicTargetState::Offline, PublicTargetState::Serving],
            ),
        );
        assert_eq!(
            status_of(&info, 100),
            "CRITICAL",
            "one remaining serving target is urgent"
        );

        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[PublicTargetState::Offline, PublicTargetState::Offline],
            ),
        );
        assert_eq!(status_of(&info, 100), "UNAVAILABLE");

        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[
                    PublicTargetState::Serving,
                    PublicTargetState::Serving,
                    PublicTargetState::Offline,
                ],
            ),
        );
        assert_eq!(status_of(&info, 100), "PARTIAL");
    }

    #[test]
    fn two_replica_chain_with_one_syncing_stays_syncing() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[PublicTargetState::Serving, PublicTargetState::Syncing],
            ),
        );
        assert_eq!(
            status_of(&info, 100),
            "SYNCING",
            "the chain itself stays SYNCING; only its last serving target is critical"
        );

        // Three replicas with two serving copies still have redundancy.
        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[
                    PublicTargetState::Serving,
                    PublicTargetState::Serving,
                    PublicTargetState::Syncing,
                ],
            ),
        );
        assert_eq!(status_of(&info, 100), "SYNCING");

        // No replica serving at all: the chain is unavailable, not critical.
        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[PublicTargetState::Syncing, PublicTargetState::Syncing],
            ),
        );
        assert_eq!(status_of(&info, 100), "UNAVAILABLE");
    }

    #[test]
    fn syncing_chain_marks_only_its_last_serving_target_critical() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        // Two-replica chain: 1001 SERVING on node 5/disk 3, 1002 SYNCING on
        // node 7/disk 1. The chain reports SYNCING, but only the replica that
        // still serves is critical: losing it makes the chain unavailable,
        // while the syncing replica already holds no serving copy.
        info.chains.insert(
            "100".to_string(),
            ChainInfo {
                chain_id: 100,
                targets: vec![
                    ChainTargetInfo {
                        target_id: 1001,
                        public_state: PublicTargetState::Serving,
                    },
                    ChainTargetInfo {
                        target_id: 1002,
                        public_state: PublicTargetState::Syncing,
                    },
                ],
                ..Default::default()
            },
        );
        info.targets = HashMap::from([
            (
                "1001".to_string(),
                hf3fs_client::TargetInfo {
                    target_id: 1001,
                    chain_id: 100,
                    node_id: Some(5),
                    disk_index: Some(3),
                    public_state: PublicTargetState::Serving,
                    ..Default::default()
                },
            ),
            (
                "1002".to_string(),
                hf3fs_client::TargetInfo {
                    target_id: 1002,
                    chain_id: 100,
                    node_id: Some(7),
                    disk_index: Some(1),
                    public_state: PublicTargetState::Syncing,
                    ..Default::default()
                },
            ),
        ]);

        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.status(&info.chains["100"]), "SYNCING");
        assert!(
            health.is_critical_disk(5, 3),
            "the last SERVING target's disk is critical"
        );
        assert!(health.is_critical_node(5));
        assert!(
            !health.is_critical_disk(7, 1),
            "the syncing replica's disk is not critical"
        );
        assert!(!health.is_critical_node(7));
        assert_eq!(health.critical_node_count(), 1);

        // Three replicas with two serving copies keep their redundancy: no
        // target, disk or node is critical even though the chain is SYNCING.
        let chain_100 = info.chains.get_mut("100").unwrap();
        chain_100.targets[1].public_state = PublicTargetState::Serving;
        chain_100.targets.push(ChainTargetInfo {
            target_id: 1003,
            public_state: PublicTargetState::Syncing,
        });
        info.targets.insert(
            "1003".to_string(),
            hf3fs_client::TargetInfo {
                target_id: 1003,
                chain_id: 100,
                node_id: Some(9),
                disk_index: Some(0),
                public_state: PublicTargetState::Syncing,
                ..Default::default()
            },
        );
        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.status(&info.chains["100"]), "SYNCING");
        assert_eq!(health.critical_node_count(), 0);
        assert_eq!(health.critical_disk_count(5), 0);
    }

    #[test]
    fn ec_group_at_the_read_threshold_is_critical() {
        // data_fragments = 2: two serving EC chains are exactly the minimum.
        let info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Offline,
        ]);
        assert_eq!(status_of(&info, 200), "CRITICAL");
        assert_eq!(status_of(&info, 201), "CRITICAL");
        assert_eq!(
            status_of(&info, 202),
            "UNAVAILABLE",
            "a lost chain itself stays UNAVAILABLE"
        );
    }

    #[test]
    fn ec_group_above_the_threshold_is_not_critical() {
        let info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        assert_eq!(status_of(&info, 200), "SERVING");
        assert_eq!(status_of(&info, 201), "SERVING");
        assert_eq!(status_of(&info, 202), "SERVING");
    }

    #[test]
    fn ec_group_below_the_threshold_is_unserviceable() {
        let info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Offline,
            PublicTargetState::Offline,
        ]);
        assert_eq!(
            status_of(&info, 200),
            "UNSERVICEABLE",
            "the EC group cannot reconstruct reads at all"
        );
        assert_eq!(status_of(&info, 201), "UNAVAILABLE");
    }

    #[test]
    fn missing_ec_chain_does_not_count_as_serving() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        // 202 vanishes from routing info: 2/3 serving → at the threshold.
        info.chains.remove("202");
        assert_eq!(status_of(&info, 200), "CRITICAL");
    }

    #[test]
    fn urgent_chains_mark_their_disks_and_nodes_critical() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        // Chain 100 is CRITICAL (one of two targets serving) and lives on
        // node 5, disks 3/4; only the serving replica (disk 3) is critical.
        // Chain 101 is healthy on node 6, disk 0.
        info.chains.insert(
            "100".to_string(),
            ChainInfo {
                chain_id: 100,
                targets: vec![
                    ChainTargetInfo {
                        target_id: 1001,
                        public_state: PublicTargetState::Serving,
                    },
                    ChainTargetInfo {
                        target_id: 1002,
                        public_state: PublicTargetState::Offline,
                    },
                ],
                ..Default::default()
            },
        );
        info.chains.insert(
            "101".to_string(),
            ChainInfo {
                chain_id: 101,
                targets: vec![ChainTargetInfo {
                    target_id: 1011,
                    public_state: PublicTargetState::Serving,
                }],
                ..Default::default()
            },
        );
        info.targets = HashMap::from([
            (
                "1001".to_string(),
                hf3fs_client::TargetInfo {
                    target_id: 1001,
                    chain_id: 100,
                    node_id: Some(5),
                    disk_index: Some(3),
                    public_state: PublicTargetState::Serving,
                    ..Default::default()
                },
            ),
            (
                "1002".to_string(),
                hf3fs_client::TargetInfo {
                    target_id: 1002,
                    chain_id: 100,
                    node_id: Some(5),
                    disk_index: Some(4),
                    public_state: PublicTargetState::Offline,
                    ..Default::default()
                },
            ),
            (
                "1011".to_string(),
                hf3fs_client::TargetInfo {
                    target_id: 1011,
                    chain_id: 101,
                    node_id: Some(6),
                    disk_index: Some(0),
                    public_state: PublicTargetState::Serving,
                    ..Default::default()
                },
            ),
        ]);

        let health = ChainHealth::from_routing_info(&info);
        assert!(health.is_critical_disk(5, 3));
        assert!(
            !health.is_critical_disk(5, 4),
            "the failed replica's disk is not critical"
        );
        assert!(!health.is_critical_disk(6, 0));
        assert!(health.is_critical_node(5));
        assert!(!health.is_critical_node(6));
        assert_eq!(health.critical_disk_count(5), 1);
        assert_eq!(health.critical_node_count(), 1);
    }

    #[test]
    fn node_local_status_is_critical_then_syncing_then_ok() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        let chain_with = |chain_id: u32, targets: &[(u64, PublicTargetState)]| ChainInfo {
            chain_id,
            targets: targets
                .iter()
                .map(|(target_id, public_state)| ChainTargetInfo {
                    target_id: *target_id,
                    public_state: *public_state,
                })
                .collect(),
            ..Default::default()
        };
        // Chain 100: 1001 SERVING on node 5 is the last serving replica, so
        // node 5 is critical; 1002 SYNCING on node 7 keeps the chain SYNCING.
        info.chains.insert(
            "100".to_string(),
            chain_with(
                100,
                &[
                    (1001, PublicTargetState::Serving),
                    (1002, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 101: two serving copies plus one syncing replica: no critical
        // node, but node 9 is syncing.
        info.chains.insert(
            "101".to_string(),
            chain_with(
                101,
                &[
                    (1011, PublicTargetState::Serving),
                    (1012, PublicTargetState::Serving),
                    (1013, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 102: node 5 carries a syncing target on top of its critical one.
        info.chains.insert(
            "102".to_string(),
            chain_with(
                102,
                &[
                    (1021, PublicTargetState::Serving),
                    (1022, PublicTargetState::Serving),
                    (1023, PublicTargetState::Syncing),
                ],
            ),
        );
        let target =
            |chain_id: u32, target_id: u64, node_id: u32, disk_index: u32, public_state| {
                (
                    target_id.to_string(),
                    hf3fs_client::TargetInfo {
                        target_id,
                        chain_id,
                        node_id: Some(node_id),
                        disk_index: Some(disk_index),
                        public_state,
                        ..Default::default()
                    },
                )
            };
        info.targets = HashMap::from([
            target(100, 1001, 5, 3, PublicTargetState::Serving),
            target(100, 1002, 7, 1, PublicTargetState::Syncing),
            target(101, 1011, 6, 0, PublicTargetState::Serving),
            target(101, 1012, 8, 0, PublicTargetState::Serving),
            target(101, 1013, 9, 0, PublicTargetState::Syncing),
            target(102, 1021, 10, 0, PublicTargetState::Serving),
            target(102, 1022, 11, 0, PublicTargetState::Serving),
            target(102, 1023, 5, 4, PublicTargetState::Syncing),
        ]);

        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.node_local_status(5), "CRITICAL");
        assert_eq!(health.node_local_status(7), "SYNCING");
        assert_eq!(health.node_local_status(9), "SYNCING");
        assert_eq!(health.node_local_status(6), "OK");
        assert_eq!(health.node_local_status(8), "OK");
        assert_eq!(health.node_local_status(10), "OK");
        assert_eq!(health.node_local_status(999), "OK", "unknown nodes are OK");
        assert_eq!(health.critical_node_count(), 1);
        assert_eq!(
            health.syncing_node_count(),
            2,
            "node 5 is critical, so it is not also counted as syncing"
        );

        // With a second serving replica on chain 100, node 5 is no longer
        // critical but still syncs through chain 102.
        info.chains.insert(
            "100".to_string(),
            chain_with(
                100,
                &[
                    (1001, PublicTargetState::Serving),
                    (1003, PublicTargetState::Serving),
                    (1002, PublicTargetState::Syncing),
                ],
            ),
        );
        let (new_target_id, new_target) = target(100, 1003, 12, 0, PublicTargetState::Serving);
        info.targets.insert(new_target_id, new_target);
        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.critical_node_count(), 0);
        assert_eq!(health.node_local_status(5), "SYNCING");
        assert_eq!(health.syncing_node_count(), 3);
    }

    #[test]
    fn disk_local_status_and_offline_disks() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        let chain_with = |chain_id: u32, targets: &[(u64, PublicTargetState)]| ChainInfo {
            chain_id,
            targets: targets
                .iter()
                .map(|(target_id, public_state)| ChainTargetInfo {
                    target_id: *target_id,
                    public_state: *public_state,
                })
                .collect(),
            ..Default::default()
        };
        // Chain 100: 1001 SERVING on node 5/disk 3 is the last serving replica,
        // 1002 SYNCING on node 7/disk 1.
        info.chains.insert(
            "100".to_string(),
            chain_with(
                100,
                &[
                    (1001, PublicTargetState::Serving),
                    (1002, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 101: node 6/disk 0 and node 8/disk 0 serving, node 9/disk 0 syncing.
        info.chains.insert(
            "101".to_string(),
            chain_with(
                101,
                &[
                    (1011, PublicTargetState::Serving),
                    (1012, PublicTargetState::Serving),
                    (1013, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 102: both targets offline on node 10/disk 0.
        info.chains.insert(
            "102".to_string(),
            chain_with(
                102,
                &[
                    (1021, PublicTargetState::Offline),
                    (1022, PublicTargetState::Lastsrv),
                ],
            ),
        );
        // Chain 103: node 11/disk 0 offline, but node 11/disk 1 still serves.
        info.chains.insert(
            "103".to_string(),
            chain_with(
                103,
                &[
                    (1031, PublicTargetState::Offline),
                    (1032, PublicTargetState::Serving),
                ],
            ),
        );
        let target =
            |target_id: u64, chain_id: u32, node_id: u32, disk_index: u32, public_state| {
                (
                    target_id.to_string(),
                    hf3fs_client::TargetInfo {
                        target_id,
                        chain_id,
                        node_id: Some(node_id),
                        disk_index: Some(disk_index),
                        public_state,
                        ..Default::default()
                    },
                )
            };
        info.targets = HashMap::from([
            target(1001, 100, 5, 3, PublicTargetState::Serving),
            target(1002, 100, 7, 1, PublicTargetState::Syncing),
            target(1011, 101, 6, 0, PublicTargetState::Serving),
            target(1012, 101, 8, 0, PublicTargetState::Serving),
            target(1013, 101, 9, 0, PublicTargetState::Syncing),
            target(1021, 102, 10, 0, PublicTargetState::Offline),
            target(1022, 102, 10, 0, PublicTargetState::Lastsrv),
            target(1031, 103, 11, 0, PublicTargetState::Offline),
            target(1032, 103, 11, 1, PublicTargetState::Serving),
        ]);

        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.disk_local_status(5, 3), "CRITICAL");
        assert_eq!(health.disk_local_status(7, 1), "SYNCING");
        assert_eq!(health.disk_local_status(9, 0), "SYNCING");
        assert_eq!(health.disk_local_status(6, 0), "OK");
        assert_eq!(health.disk_local_status(8, 0), "OK");

        assert!(health.is_offline_disk(10, 0), "all targets offline");
        assert!(
            health.is_offline_disk(11, 0),
            "the only target on the disk is offline"
        );
        assert!(
            !health.is_offline_disk(11, 1),
            "a serving target keeps the disk online"
        );
        assert!(!health.is_offline_disk(5, 3));
        assert!(
            !health.is_offline_disk(9, 0),
            "a syncing target is not offline"
        );
        assert!(
            !health.is_offline_disk(12, 0),
            "a disk with no targets is not offline"
        );

        // The table status merges the chunk-engine damage flag: DAMAGED wins
        // over OFFLINE and the target-derived status.
        assert_eq!(health.disk_status(5, 3, false), "CRITICAL");
        assert_eq!(health.disk_status(5, 3, true), "DAMAGED");
        assert_eq!(health.disk_status(7, 1, false), "SYNCING");
        assert_eq!(health.disk_status(6, 0, false), "OK");
        assert_eq!(health.disk_status(10, 0, false), "OFFLINE");
        assert_eq!(health.disk_status(10, 0, true), "DAMAGED");

        // Exclusive counts: each disk is counted once by the status priority.
        let none = HashMap::new();
        let counts = health.disk_status_counts_by_node(&none);
        assert_eq!(
            counts.get(&5),
            Some(&DiskStatusCounts {
                critical: 1,
                ..Default::default()
            })
        );
        assert_eq!(
            counts.get(&7),
            Some(&DiskStatusCounts {
                syncing: 1,
                ..Default::default()
            })
        );
        assert_eq!(
            counts.get(&11),
            Some(&DiskStatusCounts {
                offline: 1,
                // Node 11/disk 1 serves the last replica of chain 103.
                critical: 1,
                ..Default::default()
            })
        );
        assert_eq!(
            health.disk_status_totals(&none),
            DiskStatusCounts {
                damaged: 0,
                offline: 2,
                critical: 2,
                syncing: 2,
            }
        );

        // The chunk-engine damage flag wins: node 5's critical disk becomes DAMAGED.
        let damaged = HashMap::from([(5u32, HashSet::from([3u32]))]);
        let counts = health.disk_status_counts_by_node(&damaged);
        assert_eq!(
            counts.get(&5),
            Some(&DiskStatusCounts {
                damaged: 1,
                ..Default::default()
            })
        );
        let totals = health.disk_status_totals(&damaged);
        assert_eq!(totals.damaged, 1);
        assert_eq!(totals.critical, 1);
        assert_eq!(
            totals.damaged + totals.offline + totals.critical + totals.syncing,
            6
        );
    }

    #[test]
    fn severity_order_matches_the_list_sorting() {
        let order: Vec<u8> = [
            "UNAVAILABLE",
            "UNSERVICEABLE",
            "CRITICAL",
            "SYNCING",
            "PARTIAL",
            "SERVING",
        ]
        .iter()
        .map(|status| status_order(status))
        .collect();
        assert_eq!(order, vec![0, 1, 2, 3, 4, 5]);
    }

    #[test]
    fn base_status_ignores_ec_group_information() {
        let info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Offline,
        ]);
        assert_eq!(base_status(&info.chains["200"]), "SERVING");
        assert_eq!(
            ChainHealth::from_routing_info(&info).status(&info.chains["200"]),
            "CRITICAL"
        );
    }

    #[test]
    fn syncing_progress_is_relative_to_the_serving_replica_and_byte_weighted_per_disk() {
        let mut info = snapshot(&[
            PublicTargetState::Serving,
            PublicTargetState::Serving,
            PublicTargetState::Serving,
        ]);
        let chain_with = |chain_id: u32, targets: &[(u64, PublicTargetState)]| ChainInfo {
            chain_id,
            targets: targets
                .iter()
                .map(|(target_id, public_state)| ChainTargetInfo {
                    target_id: *target_id,
                    public_state: *public_state,
                })
                .collect(),
            ..Default::default()
        };
        // Chain 100: the syncing replica 1002 is at 250 of the serving 1000.
        info.chains.insert(
            "100".to_string(),
            chain_with(
                100,
                &[
                    (1001, PublicTargetState::Serving),
                    (1002, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 101: two serving replicas (500 / 800); the syncing replica 1013
        // is at 600, relative to the largest serving replica (800 → 75%).
        info.chains.insert(
            "101".to_string(),
            chain_with(
                101,
                &[
                    (1011, PublicTargetState::Serving),
                    (1012, PublicTargetState::Serving),
                    (1013, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 102: empty serving replica → no measurable target size.
        info.chains.insert(
            "102".to_string(),
            chain_with(
                102,
                &[
                    (1021, PublicTargetState::Serving),
                    (1022, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 103: the syncing replica is larger than its reference → clamped.
        info.chains.insert(
            "103".to_string(),
            chain_with(
                103,
                &[
                    (1031, PublicTargetState::Serving),
                    (1032, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 105 has no node/disk resolution for its targets; progress is
        // still reported because it only needs used sizes.
        info.chains.insert(
            "105".to_string(),
            chain_with(
                105,
                &[
                    (1051, PublicTargetState::Serving),
                    (1052, PublicTargetState::Syncing),
                ],
            ),
        );
        // Chain 106: the syncing replica has not copied any byte yet while its
        // serving reference holds data → no measurable progress.
        info.chains.insert(
            "106".to_string(),
            chain_with(
                106,
                &[
                    (1061, PublicTargetState::Serving),
                    (1062, PublicTargetState::Syncing),
                ],
            ),
        );
        let target = |chain_id: u32,
                      target_id: u64,
                      node_id: u32,
                      disk_index: u32,
                      public_state,
                      used_size| {
            (
                target_id.to_string(),
                hf3fs_client::TargetInfo {
                    target_id,
                    chain_id,
                    node_id: Some(node_id),
                    disk_index: Some(disk_index),
                    public_state,
                    used_size,
                    ..Default::default()
                },
            )
        };
        info.targets = HashMap::from([
            target(100, 1001, 5, 3, PublicTargetState::Serving, 1_000),
            // 1002 and 1013 share node 7/disk 1: 850 current of 1800
            // expected bytes, i.e. byte-weighted disk progress of 47.2%.
            target(100, 1002, 7, 1, PublicTargetState::Syncing, 250),
            target(101, 1011, 6, 0, PublicTargetState::Serving, 500),
            target(101, 1012, 8, 0, PublicTargetState::Serving, 800),
            target(101, 1013, 7, 1, PublicTargetState::Syncing, 600),
            target(102, 1021, 9, 0, PublicTargetState::Serving, 0),
            target(102, 1022, 9, 1, PublicTargetState::Syncing, 0),
            target(103, 1031, 10, 0, PublicTargetState::Serving, 100),
            target(103, 1032, 10, 1, PublicTargetState::Syncing, 500),
        ]);
        info.targets.insert(
            "1051".to_string(),
            hf3fs_client::TargetInfo {
                target_id: 1051,
                chain_id: 105,
                public_state: PublicTargetState::Serving,
                used_size: 100,
                ..Default::default()
            },
        );
        info.targets.insert(
            "1052".to_string(),
            hf3fs_client::TargetInfo {
                target_id: 1052,
                chain_id: 105,
                public_state: PublicTargetState::Syncing,
                used_size: 50,
                ..Default::default()
            },
        );
        info.targets.insert(
            "1061".to_string(),
            hf3fs_client::TargetInfo {
                target_id: 1061,
                chain_id: 106,
                public_state: PublicTargetState::Serving,
                used_size: 500,
                ..Default::default()
            },
        );
        info.targets.insert(
            "1062".to_string(),
            hf3fs_client::TargetInfo {
                target_id: 1062,
                chain_id: 106,
                public_state: PublicTargetState::Syncing,
                used_size: 0,
                ..Default::default()
            },
        );

        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(
            health.target_sync_progress(1002),
            Some(25.0),
            "syncing size relative to the chain's serving replica"
        );
        assert_eq!(health.target_sync_progress(1013), Some(75.0));
        assert_eq!(
            health.target_sync_progress(1022),
            None,
            "a zero used size has no measurable progress"
        );
        assert_eq!(
            health.target_sync_progress(1062),
            None,
            "a target with no copied bytes keeps the plain SYNCING badge"
        );
        assert_eq!(
            health.target_sync_progress(1032),
            Some(100.0),
            "progress never exceeds 100%"
        );
        assert_eq!(
            health.target_sync_progress(1052),
            Some(50.0),
            "progress does not require the target's node/disk resolution"
        );
        assert_eq!(
            health.target_sync_progress(1001),
            None,
            "serving targets have no recovery progress"
        );
        assert_eq!(
            health.target_sync_progress(9999),
            None,
            "unknown targets have no recovery progress"
        );

        // Disk 7/1 has two syncing targets: (250 + 600) current bytes over
        // (1000 + 800) expected bytes = 47.2%.
        let disk_progress = health.disk_sync_progress(7, 1).expect("disk progress");
        assert!(
            (disk_progress - 850.0 / 1800.0 * 100.0).abs() < 1e-9,
            "disk progress is current bytes over expected bytes"
        );
        assert_eq!(health.disk_sync_progress(5, 3), None);
        assert_eq!(
            health.disk_sync_progress(9, 1),
            None,
            "a zero expected size has no meaningful disk progress"
        );
        assert_eq!(health.disk_sync_progress(7, 9), None);

        // A syncing target without target info cannot contribute progress.
        info.chains.insert(
            "104".to_string(),
            chain_with(
                104,
                &[
                    (1041, PublicTargetState::Serving),
                    (1042, PublicTargetState::Syncing),
                ],
            ),
        );
        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.target_sync_progress(1042), None);
    }

    #[test]
    fn disk_progress_stays_continuous_when_a_chain_finishes_syncing() {
        let mut info = RoutingInfo::default();
        let chain_with = |chain_id: u32, targets: &[(u64, PublicTargetState)]| ChainInfo {
            chain_id,
            targets: targets
                .iter()
                .map(|(target_id, public_state)| ChainTargetInfo {
                    target_id: *target_id,
                    public_state: *public_state,
                })
                .collect(),
            ..Default::default()
        };
        // Disk 7/1 carries one already-serving target plus two syncing
        // replicas from different chains (each sourced from another disk).
        info.chains.insert(
            "500".to_string(),
            chain_with(500, &[(5001, PublicTargetState::Serving)]),
        );
        info.chains.insert(
            "501".to_string(),
            chain_with(
                501,
                &[
                    (5011, PublicTargetState::Serving),
                    (5012, PublicTargetState::Syncing),
                ],
            ),
        );
        info.chains.insert(
            "502".to_string(),
            chain_with(
                502,
                &[
                    (5021, PublicTargetState::Serving),
                    (5022, PublicTargetState::Syncing),
                ],
            ),
        );
        let target = |target_id: u64,
                      chain_id: u32,
                      node_id: u32,
                      disk_index: u32,
                      public_state,
                      used_size| {
            (
                target_id.to_string(),
                hf3fs_client::TargetInfo {
                    target_id,
                    chain_id,
                    node_id: Some(node_id),
                    disk_index: Some(disk_index),
                    public_state,
                    used_size,
                    ..Default::default()
                },
            )
        };
        info.targets = HashMap::from([
            target(5001, 500, 7, 1, PublicTargetState::Serving, 500),
            target(5011, 501, 8, 0, PublicTargetState::Serving, 1_000),
            target(5012, 501, 7, 1, PublicTargetState::Syncing, 200),
            target(5021, 502, 9, 0, PublicTargetState::Serving, 500),
            target(5022, 502, 7, 1, PublicTargetState::Syncing, 300),
        ]);

        // Current 500 + 200 + 300 = 1000 bytes out of the expected
        // 500 + 1000 + 500 = 2000 bytes: 50%.
        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.disk_sync_progress(7, 1), Some(50.0));

        // Chain 501 finishes syncing: its replica becomes SERVING at its final
        // size and stays on the disk. The expected total is unchanged, so the
        // disk percentage moves to 1800 / 2000 = 90% instead of dropping back
        // to the remaining chain's 60%.
        info.chains.get_mut("501").unwrap().targets[1].public_state = PublicTargetState::Serving;
        let target = info.targets.get_mut("5012").unwrap();
        target.public_state = PublicTargetState::Serving;
        target.used_size = 1_000;
        let health = ChainHealth::from_routing_info(&info);
        assert_eq!(health.disk_sync_progress(7, 1), Some(90.0));
    }
}
