use std::collections::HashMap;

use hf3fs_client::RoutingInfo;

use crate::components::{self, LayoutContext};
use crate::state::{GcNodeDiskStatus, StorageNodeSpaceInfo};

use super::common::*;

// GC Worker detail page
// ---------------------------------------------------------------------------

pub fn detail_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    id: &str,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    gc_chain_index: &HashMap<u32, hf3fs_client::GcChainSummary>,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let node_id: u32 = id.parse().unwrap_or(0);

    let node = match info.nodes.get(id) {
        Some(n) => n,
        None => return components::not_found_page(ctx, "GC Worker Node", id),
    };

    let status_str = components::node_status_str(&node.status);
    let config_str = components::config_status_str(&node.config_status);
    let release_str = components::format_release_version(&node.app.release_version);
    let badge_status = components::status_badge(status_str);
    let badge_config = components::status_badge(config_str);
    let escaped_hostname = components::html_escape(&node.app.hostname);
    let hostname_link = format!(
        r#"<a href="{}/nodes?f_hostname={}" class="id-link">{escaped_hostname}</a>"#,
        ctx.cluster_prefix,
        components::url_encode(&node.app.hostname),
    );
    let escaped_heartbeat = components::html_escape(&node.last_heartbeat_ts);
    let escaped_release = components::html_escape(&release_str);
    let pid = node.app.pid;
    let cfg_ver = node.config_version;

    let endpoints_str = {
        let eps: Vec<String> = node
            .app
            .service_groups
            .iter()
            .filter(|sg| !sg.services.iter().any(|s| s == "Core"))
            .flat_map(|sg| sg.endpoints.iter())
            .map(|e| components::html_escape(e))
            .collect();
        eps.join(", ")
    };
    let endpoints_row = if endpoints_str.is_empty() {
        String::new()
    } else {
        format!(
            r#"<div class="detail-row"><div class="label">Endpoints</div><div class="value" style="font-size:12px">{endpoints_str}</div></div>"#
        )
    };

    let info_card = format!(
        r#"<div class="detail-card">
  <h3>Node Info</h3>
  <div class="detail-row"><div class="label">Node ID</div><div class="value">{node_id}</div></div>
  <div class="detail-row"><div class="label">Hostname</div><div class="value">{hostname_link}</div></div>
  <div class="detail-row"><div class="label">Status</div><div class="value">{badge_status}</div></div>
  <div class="detail-row"><div class="label">Last Heartbeat</div><div class="value">{escaped_heartbeat}</div></div>
  <div class="detail-row"><div class="label">PID</div><div class="value">{pid}</div></div>
  <div class="detail-row"><div class="label">Config Version</div><div class="value">{cfg_ver}</div></div>
  <div class="detail-row"><div class="label">Config Status</div><div class="value">{badge_config}</div></div>
  <div class="detail-row"><div class="label">Release Version</div><div class="value">{escaped_release}</div></div>
  {endpoints_row}
</div>"#,
    );

    let (disk_summary_card, disk_table, active_chains_table, errors_table) =
        gc_node_disk_section(ctx, node_id, gc_disk_status, gc_chain_index, space_info);

    let back_url = format!("{}/gc", ctx.cluster_prefix);
    let content = format!(
        r#"<div class="header">
  <h1>GC Worker {node_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to GC Status</a></div>
</div>
<div class="detail-grid" style="grid-template-columns: 1fr 1fr">
  {info_card}
  {disk_summary_card}
</div>
<div class="detail-grid">
  {active_chains_table}
  {errors_table}
  {disk_table}
</div>"#,
    );

    components::layout(ctx, &content)
}

/// Extract the GC disk status section for embedding in the node detail page.
/// Returns (summary_card, disk_table, active_chains_table, chain_errors_table)
/// so the caller can place them in the appropriate layout positions.
pub fn gc_node_disk_section(
    ctx: &LayoutContext,
    node_id: u32,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    _gc_chain_index: &HashMap<u32, hf3fs_client::GcChainSummary>,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> (String, String, String, String) {
    match gc_disk_status.get(&node_id) {
        Some(gcs) => {
            let fetched_at = components::html_escape(&gcs.fetched_at);
            let error_row = if let Some(err) = &gcs.last_error {
                format!(
                    r#"<div class="detail-row"><div class="label">Last Error</div><div class="value" style="color:#ef4444">{}</div></div>"#,
                    components::html_escape(err)
                )
            } else {
                String::new()
            };

            let total_cap: u64 = gcs.disks.iter().map(|d| d.disk_capacity).sum();
            let total_free: u64 = gcs.disks.iter().map(|d| d.disk_free).sum();
            let total_used = total_cap.saturating_sub(total_free);
            let total_chains: u32 = gcs.disks.iter().map(|d| d.total_chains).sum();
            let total_local_head: u32 = gcs.disks.iter().map(|d| d.local_head_chains).sum();
            let agg_pct = if total_cap > 0 {
                total_used as f64 / total_cap as f64 * 100.0
            } else {
                0.0
            };

            // Render a compact state summary: only non-zero counts, colored pills.
            let state_pills = chain_state_pills(gcs);
            let chain_state_row = if !state_pills.is_empty() {
                format!(
                    r#"<div class="detail-row"><div class="label">Chain States</div><div class="value">{state_pills}</div></div>"#
                )
            } else {
                String::new()
            };

            let summary_card = format!(
                r#"<div class="detail-card">
  <h3>Disk Status</h3>
  <div class="detail-row"><div class="label">Fetched At</div><div class="value">{fetched_at}</div></div>
  <div class="detail-row"><div class="label">Disks</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Total Capacity</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Total Used</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Total Free</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Overall Usage</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Total Chains</div><div class="value">{total_chains} <span style="color:#94a3b8;font-size:11px">({total_local_head} local head)</span></div></div>
  {chain_state_row}
  {error_row}
</div>"#,
                gcs.disks.len(),
                components::format_bytes(total_cap),
                components::format_bytes(total_used),
                components::format_bytes(total_free),
                usage_bar(agg_pct),
            );

            let disk_rows = disk_table_rows(node_id, &gcs.disks, ctx.cluster_prefix, space_info);
            let disk_count = gcs.disks.len();
            let disk_table = format!(
                r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Disks ({disk_count})</h3>
  <table>
  <thead><tr>
    <th>Storage Node</th><th>Disk Index</th><th>Capacity</th>
    <th>Used</th><th>Free</th><th>Usage</th><th>EC Used</th><th>Chains</th>
    <th>Last Scan</th><th>Top Chains by Usage</th>
  </tr></thead>
  <tbody>{disk_rows}</tbody>
  </table>
</div>"#,
            );

            // Active (non-idle) chains table — collect from all disks.
            let active_chains_table = active_chains_section(ctx, node_id, gcs, space_info);

            // Chain-level error table for this node.
            let errors_table =
                chain_errors_table(ctx.cluster_prefix, &[(node_id, gcs)], space_info);

            (summary_card, disk_table, active_chains_table, errors_table)
        }
        None => (
            r#"<div class="detail-card">
  <h3>Disk Status</h3>
  <p style="color:#94a3b8;font-size:13px">Disk status not yet available (polling in progress).</p>
</div>"#
                .to_string(),
            String::new(),
            String::new(),
            String::new(),
        ),
    }
}

// ---------------------------------------------------------------------------

pub fn disk_detail_page(
    ctx: &LayoutContext,
    gc_node_id: u32,
    storage_node_id: u32,
    disk_index: u32,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    gc_chain_index: &HashMap<u32, hf3fs_client::GcChainSummary>,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let back_url = format!("{}/gc/{}", ctx.cluster_prefix, gc_node_id);
    let title = format!("Storage Node {storage_node_id} Disk {disk_index}");

    let gcs = match gc_disk_status.get(&gc_node_id) {
        Some(g) => g,
        None => {
            let content = format!(
                r#"<div class="header">
  <h1>{title}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to GC Worker {gc_node_id}</a></div>
</div>
<p style="color:#94a3b8;font-size:13px">Disk status not yet available (polling in progress).</p>"#
            );
            return components::layout(ctx, &content);
        }
    };

    // Locate by (storage_node_id, disk_index) — both fields are needed because
    // two storage nodes on the same hostname can have identical disk_index values.
    let disk = match gcs
        .disks
        .iter()
        .find(|d| d.node_id == storage_node_id && d.disk_index == disk_index)
    {
        Some(d) => d,
        None => {
            let content = format!(
                r#"<div class="header">
  <h1>{title}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to GC Worker {gc_node_id}</a></div>
</div>
<p style="color:#ef4444;font-size:13px">Disk (storage node {storage_node_id}, index {disk_index}) not found.</p>"#
            );
            return components::layout(ctx, &content);
        }
    };

    let path = components::html_escape(&disk.disk_path);
    let capacity_str = components::format_bytes(disk.disk_capacity);
    let free_str = components::format_bytes(disk.disk_free);
    let used = disk.disk_capacity.saturating_sub(disk.disk_free);
    let used_str = components::format_bytes(used);
    let disk_usage_pct = if disk.disk_capacity > 0 {
        used as f64 / disk.disk_capacity as f64 * 100.0
    } else {
        0.0
    };
    let last_update = components::html_escape(&disk.last_update_time);
    let node_id = disk.node_id;
    let disk_index_cell = components::disk_index_target_link(
        ctx.cluster_prefix,
        Some(node_id),
        Some(disk_index),
        crate::state::disk_media_at(space_info, node_id, disk_index),
    );

    // Disk summary card.
    let summary_card = format!(
        r#"<div class="detail-card">
  <h3>Disk Info</h3>
  <div class="detail-row"><div class="label">Storage Node ID</div><div class="value">{node_id}</div></div>
  <div class="detail-row"><div class="label">Disk Index</div><div class="value">{disk_index_cell}</div></div>
  <div class="detail-row"><div class="label">Disk Path</div><div class="value">{path}</div></div>
  <div class="detail-row"><div class="label">Capacity</div><div class="value">{capacity_str}</div></div>
  <div class="detail-row"><div class="label">Used</div><div class="value">{used_str}</div></div>
  <div class="detail-row"><div class="label">Free</div><div class="value">{free_str}</div></div>
  <div class="detail-row"><div class="label">Disk Usage</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">EC Target Used</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Total Chains</div><div class="value">{} <span style="color:#94a3b8;font-size:11px">({} local head)</span></div></div>
  <div class="detail-row"><div class="label">Last Scan</div><div class="value">{last_update}</div></div>
</div>"#,
        usage_bar(disk_usage_pct),
        components::format_bytes(disk.ec_target_used_size),
        disk.total_chains,
        disk.local_head_chains,
    );

    // Per-chain table — all CR chains on this disk.
    // For each chain in disk.chains:
    //   - is_local_head=true  → use chain.total_size directly (scanned by this GC worker)
    //   - is_local_head=false → look up gc_chain_index for size data from the head GC worker

    // Helper: resolve total_size for a chain — local-head chains use their own data;
    // non-head chains look up the cluster-wide gc_chain_index.
    let resolve_size = |c: &hf3fs_client::GcChainSummary| -> u64 {
        if c.is_local_head {
            c.total_size
        } else {
            gc_chain_index
                .get(&c.chain_id)
                .map(|idx| idx.total_size)
                .unwrap_or(0)
        }
    };

    // Sort: head chains first, then by usage descending.
    let mut sorted_chains: Vec<&hf3fs_client::GcChainSummary> = disk.chains.iter().collect();
    sorted_chains.sort_by(|a, b| {
        b.is_local_head.cmp(&a.is_local_head).then_with(|| {
            let size_a = resolve_size(a);
            let size_b = resolve_size(b);
            size_b.cmp(&size_a)
        })
    });

    // Collect all table names from chains (resolving non-head via gc_chain_index)
    // and assign colors.
    let mut all_tables: Vec<String> = sorted_chains
        .iter()
        .flat_map(|c| {
            let src = if c.is_local_head {
                c
            } else {
                gc_chain_index.get(&c.chain_id).unwrap_or(c)
            };
            src.table_stats.iter().map(|t| t.table.clone())
        })
        .collect();
    all_tables.sort_unstable();
    all_tables.dedup();

    let table_color_map: std::collections::HashMap<&str, &str> = all_tables
        .iter()
        .enumerate()
        .map(|(i, t)| (t.as_str(), TABLE_COLORS[i % TABLE_COLORS.len()]))
        .collect();

    // Table legend (shown only if any chain has table stats).
    let mut table_legend = String::new();
    for t in &all_tables {
        let color = table_color_map[t.as_str()];
        let escaped = components::html_escape(t);
        use std::fmt::Write;
        let _ = write!(
            table_legend,
            r#"<span style="display:inline-flex;align-items:center;gap:3px;margin-right:10px;font-size:11px"><span style="display:inline-block;width:8px;height:8px;border-radius:2px;background:{color}"></span>{escaped}</span>"#
        );
    }

    // Build a chain_id → head GC worker node_id map from all gc_disk_status entries.
    // This lets non-head chain rows link to the GC worker that holds the head target.
    let chain_head_gc_node: HashMap<u32, u32> = gc_disk_status
        .iter()
        .flat_map(|(&nid, gcs)| {
            gcs.disks.iter().flat_map(move |disk| {
                disk.chains
                    .iter()
                    .filter(|ch| ch.is_local_head)
                    .map(move |ch| (ch.chain_id, nid))
            })
        })
        .collect();

    // Build a chain_id → first non-head (gc_node_id, storage_node_id, disk_index) map.
    let chain_nonhead_loc: HashMap<u32, (u32, u32, u32)> = gc_disk_status
        .iter()
        .flat_map(|(&nid, gcs)| {
            gcs.disks.iter().flat_map(move |disk| {
                disk.chains
                    .iter()
                    .filter(|ch| !ch.is_local_head)
                    .map(move |ch| (ch.chain_id, (nid, disk.node_id, disk.disk_index)))
            })
        })
        .collect();

    let mut chain_rows = String::new();
    for c in &sorted_chains {
        // For non-head chains, resolve display data from the cluster-wide index.
        let resolved = if c.is_local_head {
            (*c).clone()
        } else {
            gc_chain_index
                .get(&c.chain_id)
                .cloned()
                .unwrap_or_else(|| (*c).clone())
        };
        let chain_url = format!("{}/gc-chain/{}", ctx.cluster_prefix, c.chain_id);
        let chain_link = format!(
            r#"<a href="{chain_url}" class="id-link">{}</a>"#,
            c.chain_id
        );
        let size_str = components::format_bytes(resolved.total_size);
        // For non-head chains, add a link to the GC worker that holds the head target.
        let role_badge: String = if c.is_local_head {
            if let Some(&(gc_nid, storage_nid, disk_idx)) = chain_nonhead_loc.get(&c.chain_id) {
                let nonhead_url = format!(
                    "{}/gc/{}/disk/{}/{}",
                    ctx.cluster_prefix, gc_nid, storage_nid, disk_idx
                );
                format!(
                    r#"<a href="{nonhead_url}" class="badge green" style="text-decoration:none" title="non-head on GC node {gc_nid}">Head</a>"#
                )
            } else {
                r#"<span class="badge green">Head</span>"#.to_string()
            }
        } else if let Some(&head_nid) = chain_head_gc_node.get(&c.chain_id) {
            // Find which disk on that GC worker has this chain as head, to link to disk detail.
            let head_disk = gc_disk_status.get(&head_nid).and_then(|gcs| {
                gcs.disks.iter().find(|disk| {
                    disk.chains
                        .iter()
                        .any(|ch| ch.chain_id == c.chain_id && ch.is_local_head)
                })
            });
            let head_url = if let Some(disk) = head_disk {
                // Link to the specific disk detail page of the head GC worker.
                format!(
                    "{}/gc/{}/disk/{}/{}",
                    ctx.cluster_prefix, head_nid, disk.node_id, disk.disk_index
                )
            } else {
                format!("{}/gc/{}", ctx.cluster_prefix, head_nid)
            };
            format!(
                r#"<a href="{head_url}" class="badge gray" style="text-decoration:none" title="head on GC node {head_nid}">Non-head</a>"#
            )
        } else {
            r#"<span class="badge gray">Non-head</span>"#.to_string()
        };

        // GC state badge — use resolved data so non-head chains also show state.
        let state_badge = match resolved.state.as_str() {
            "LISTING" => r#"<span class="badge green">Listing</span>"#,
            "MERGING" => r#"<span class="badge green">Merging</span>"#,
            "EVICTING" => r#"<span class="badge yellow">Evicting</span>"#,
            _ => r#"<span class="badge gray">Idle</span>"#,
        };

        // Phase durations (ms).
        let durations = if !resolved.last_gc_time.is_empty() {
            format!(
                "L:{}ms M:{}ms E:{}ms",
                resolved.last_list_duration_ms,
                resolved.last_merge_duration_ms,
                resolved.last_gc_duration_ms
            )
        } else {
            String::new()
        };

        // Eviction stats.
        let eviction_stats = if resolved.evicted_blobs > 0 {
            format!(
                "{} evicted ({}), {} skipped",
                resolved.evicted_blobs,
                components::format_bytes(resolved.evicted_size),
                resolved.skipped_blobs
            )
        } else {
            String::new()
        };

        // Last error.
        let error_cell = if !resolved.last_error.is_empty() {
            let err_text = components::html_escape(&resolved.last_error);
            let err_time = components::html_escape(&resolved.last_error_time);
            format!(
                r#"<span style="color:#ef4444;font-size:11px" title="{err_text}">{err_time}</span>"#
            )
        } else {
            String::new()
        };

        // For non-head chains, annotate that GC timing data comes from the head.
        let last_gc = if !c.is_local_head && !resolved.last_gc_time.is_empty() {
            let head_nid = chain_head_gc_node.get(&c.chain_id).copied().unwrap_or(0);
            let time_str = components::html_escape(&resolved.last_gc_time);
            format!(r#"<span title="from head GC worker node {head_nid}">{time_str}</span>"#)
        } else {
            components::html_escape(&resolved.last_gc_time)
        };

        let total_blobs = if resolved.total_blobs > 0 {
            resolved.total_blobs.to_string()
        } else {
            String::new()
        };
        let scan_start = if !resolved.scan_start_time.is_empty() {
            components::html_escape(&resolved.scan_start_time)
        } else {
            String::new()
        };

        // Combined per-table usage bar (relative to per-chain capacity limit).
        let combined_bar = render_table_capacity_bar(
            &resolved.table_stats,
            resolved.total_size,
            resolved.capacity_limit,
            &table_color_map,
        );

        let cap_str = components::format_bytes(resolved.capacity_limit);
        chain_rows.push_str(&format!(
            r#"<tr>
  <td>{chain_link}</td>
  <td>{role_badge}</td>
  <td>{state_badge}</td>
  <td style="font-size:12px">{cap_str}</td>
  <td>{size_str}</td>
  <td style="min-width:180px">{combined_bar}</td>
  <td style="font-size:11px;color:#64748b">{total_blobs}</td>
  <td style="font-size:11px;color:#64748b;white-space:nowrap">{scan_start}</td>
  <td style="font-size:11px;color:#64748b;white-space:nowrap">{durations}</td>
  <td style="font-size:11px">{eviction_stats}</td>
  <td style="font-size:12px;color:#64748b">{last_gc}</td>
  <td>{error_cell}</td>
</tr>"#,
        ));
    }

    let head_count = sorted_chains.iter().filter(|c| c.is_local_head).count();
    let total_count = sorted_chains.len();
    let legend_section = if !table_legend.is_empty() {
        format!(
            r#"<div style="margin-bottom:6px;font-size:11px;color:#64748b">Tables: {table_legend}</div>"#
        )
    } else {
        String::new()
    };

    let chain_table = format!(
        r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>CR Chains ({total_count} total, {head_count} local head)</h3>
  {legend_section}
  <div style="overflow-x:auto">
  <table style="min-width:max-content">
  <thead><tr>
    <th>Chain ID</th><th>Role</th><th>State</th><th>Capacity</th><th>Used Size</th><th>Usage</th>
    <th>Blobs</th><th>Scan Start</th><th>Durations (L/M/E ms)</th><th>Eviction</th><th>Last GC</th><th>Error</th>
  </tr></thead>
  <tbody>{chain_rows}</tbody>
  </table>
  </div>
</div>"#,
    );

    let content = format!(
        r#"<div class="header">
  <h1>{title}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to GC Worker {gc_node_id}</a></div>
</div>
<div class="detail-grid">
  {summary_card}
  {chain_table}
</div>"#,
    );

    components::layout(ctx, &content)
}

// ---------------------------------------------------------------------------
// GC Chain detail page  — /gc-chain/{chain_id}
// ---------------------------------------------------------------------------

pub fn chain_detail_page(
    ctx: &LayoutContext,
    chain_id: u32,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    gc_chain_index: &HashMap<u32, hf3fs_client::GcChainSummary>,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let back_url = format!("{}/gc", ctx.cluster_prefix);
    let title = format!("GC Chain {chain_id}");

    // Find the chain's head entry: prefer gc_chain_index (cluster-wide aggregate),
    // then fall back to searching gc_disk_status for the head entry.
    let chain = match gc_chain_index.get(&chain_id) {
        Some(c) if c.is_local_head => c.clone(),
        Some(c) => gc_disk_status
            .values()
            .flat_map(|gcs| gcs.disks.iter())
            .flat_map(|d| d.chains.iter())
            .find(|c| c.chain_id == chain_id && c.is_local_head)
            .cloned()
            .unwrap_or_else(|| c.clone()),
        None => {
            match gc_disk_status
                .values()
                .flat_map(|gcs| gcs.disks.iter())
                .flat_map(|d| d.chains.iter())
                .find(|c| c.chain_id == chain_id)
            {
                Some(c) => c.clone(),
                None => {
                    let content = format!(
                        r#"<div class="header">
  <h1>{title}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to GC Status</a></div>
</div>
<p style="color:#94a3b8;font-size:13px">Chain {chain_id} not found in current GC disk status.</p>"#
                    );
                    return components::layout(ctx, &content);
                }
            }
        }
    };

    // Find the GC worker and disk that own this chain as head (for linking).
    let head_location: Option<(u32, u32, u32)> =
        gc_disk_status.iter().find_map(|(&gc_nid, gcs)| {
            gcs.disks.iter().find_map(|d| {
                d.chains
                    .iter()
                    .find(|c| c.chain_id == chain_id && c.is_local_head)
                    .map(|_| (gc_nid, d.node_id, d.disk_index))
            })
        });

    let role_str = if chain.is_local_head {
        "Local Head"
    } else {
        "Non-head"
    };
    let state_str = chain.state.clone();
    let state_badge = match state_str.as_str() {
        "LISTING" => r#"<span class="badge green">Listing</span>"#,
        "MERGING" => r#"<span class="badge green">Merging</span>"#,
        "EVICTING" => r#"<span class="badge yellow">Evicting</span>"#,
        _ => r#"<span class="badge gray">Idle</span>"#,
    };

    let capacity_str = components::format_bytes(chain.capacity_limit);
    let total_size_str = components::format_bytes(chain.total_size);
    let usage_pct = if chain.capacity_limit > 0 {
        chain.total_size as f64 / chain.capacity_limit as f64 * 100.0
    } else {
        0.0
    };

    let gc_location = if let Some((gc_nid, storage_nid, disk_idx)) = head_location {
        let disk_url = format!(
            "{}/gc/{}/disk/{}/{}",
            ctx.cluster_prefix, gc_nid, storage_nid, disk_idx
        );
        let disk_label = components::disk_media_prefixed(
            crate::state::disk_media_at(space_info, storage_nid, disk_idx),
            &format!("Disk:{disk_idx}"),
        );
        format!(
            r#"<a href="{disk_url}" class="id-link">GC:{gc_nid} / Storage:{storage_nid} / {disk_label}</a>"#
        )
    } else {
        r#"<span style="color:#94a3b8">—</span>"#.to_string()
    };

    let scan_start = if chain.scan_start_time.is_empty() {
        r#"<span style="color:#94a3b8">—</span>"#.to_string()
    } else {
        components::html_escape(&chain.scan_start_time)
    };

    let durations = if !chain.last_gc_time.is_empty() {
        format!(
            "L:{}ms / M:{}ms / E:{}ms",
            chain.last_list_duration_ms, chain.last_merge_duration_ms, chain.last_gc_duration_ms
        )
    } else {
        r#"<span style="color:#94a3b8">—</span>"#.to_string()
    };

    let last_gc_time = if chain.last_gc_time.is_empty() {
        r#"<span style="color:#94a3b8">—</span>"#.to_string()
    } else {
        components::html_escape(&chain.last_gc_time)
    };

    let eviction_str = if chain.evicted_blobs > 0 {
        format!(
            "{} blobs ({}), {} skipped",
            chain.evicted_blobs,
            components::format_bytes(chain.evicted_size),
            chain.skipped_blobs
        )
    } else if chain.last_gc_time.is_empty() {
        r#"<span style="color:#94a3b8">—</span>"#.to_string()
    } else {
        "0".to_string()
    };

    let chain_url = format!("{}/chains/{}", ctx.cluster_prefix, chain_id);
    let info_row = format!(
        r#"<tr>
  <td><a href="{chain_url}" class="id-link">{chain_id}</a></td>
  <td>{state_badge}</td>
  <td>{role_str}</td>
  <td>{gc_location}</td>
  <td style="font-size:12px">{capacity_str}</td>
  <td>{total_size_str}</td>
  <td style="min-width:120px">{}</td>
  <td>{}</td>
  <td style="font-size:12px">{scan_start}</td>
  <td style="font-size:12px">{durations}</td>
  <td style="font-size:12px">{eviction_str}</td>
  <td style="font-size:12px">{last_gc_time}</td>
</tr>"#,
        usage_bar(usage_pct),
        chain.total_blobs,
    );

    let info_table = format!(
        r#"<table>
  <thead><tr>
    <th>Chain ID</th><th>State</th><th>Role</th><th>Location</th><th>Capacity</th><th>Total Size</th><th>Usage</th><th>Blobs</th><th>Scan Start</th><th>Durations (L/M/E)</th><th>Last Eviction</th><th>Last GC Time</th>
  </tr></thead>
  <tbody>{info_row}</tbody>
</table>"#,
    );

    let error_section = if !chain.last_error.is_empty() {
        let err_time = components::html_escape(&chain.last_error_time);
        let err_text = components::html_escape(&chain.last_error);
        format!(
            r#"<div style="padding:8px 14px;color:#ef4444;font-size:12px;margin-top:8px;border-radius:6px;background:#fee2e2;border:1px solid #fca5a5">
  <strong>Last Error ({err_time})</strong>: {err_text}
</div>"#
        )
    } else {
        String::new()
    };

    // Build a color map for tables from this chain's table_stats.
    let all_tables: Vec<String> = chain
        .table_stats
        .iter()
        .map(|ts| ts.table.clone())
        .collect();
    let table_color_map: std::collections::HashMap<&str, &str> = all_tables
        .iter()
        .enumerate()
        .map(|(i, t)| (t.as_str(), TABLE_COLORS[i % TABLE_COLORS.len()]))
        .collect();

    // ── Table 1: Per-table details, sorted by total_size descending ──
    let mut sorted_tables: Vec<&hf3fs_client::GcTableStats> = chain.table_stats.iter().collect();
    sorted_tables.sort_by(|a, b| b.total_size.cmp(&a.total_size));

    let mut table_rows = String::new();
    for ts in &sorted_tables {
        let color = table_color_map
            .get(ts.table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let escaped_table = components::html_escape(&ts.table);
        let size_str = components::format_bytes(ts.total_size);
        let table_usage_pct = if chain.capacity_limit > 0 {
            ts.total_size as f64 / chain.capacity_limit as f64 * 100.0
        } else {
            0.0
        };
        let oldest = if ts.oldest_access_time.is_empty() {
            r#"<span style="color:#94a3b8">—</span>"#.to_string()
        } else {
            components::html_escape(&ts.oldest_access_time)
        };
        let newest = if ts.newest_access_time.is_empty() {
            r#"<span style="color:#94a3b8">—</span>"#.to_string()
        } else {
            components::html_escape(&ts.newest_access_time)
        };
        // Show both reuse-age medians with their full distributions on hover.
        let reuse = render_reuse_age("Reuse", &ts.reuse_age_distribution);
        let state_reuse = render_reuse_age("State Reuse", &ts.state_reuse_age_distribution);
        // Access-count median and zero-access blob ratio.
        let access_count = render_access_count("Access Count", &ts.access_count_distribution);
        let zero_access = render_zero_ratio(ts.zero_access_count_ratio);
        let mut size_breakdown = String::new();
        if !ts.blob_count_by_size.is_empty() {
            let mut sizes: Vec<(&String, &u64)> = ts.blob_count_by_size.iter().collect();
            sizes.sort_by(|a, b| {
                a.0.parse::<u64>()
                    .unwrap_or(0)
                    .cmp(&b.0.parse::<u64>().unwrap_or(0))
            });
            for (size_bytes_str, count) in &sizes {
                if !size_breakdown.is_empty() {
                    size_breakdown.push_str(", ");
                }
                size_breakdown.push_str(&format!(
                    "{}&times;{}",
                    count,
                    components::format_bytes(size_bytes_str.parse::<u64>().unwrap_or(0)),
                ));
            }
        } else {
            size_breakdown.push_str(r#"<span style="color:#94a3b8">—</span>"#);
        }
        let table_bar = if chain.capacity_limit > 0 {
            components::usage_bar(table_usage_pct)
        } else {
            String::new()
        };
        table_rows.push_str(&format!(
            r#"<tr>
  <td><span style="display:inline-block;width:10px;height:10px;border-radius:2px;background:{color};vertical-align:middle;margin-right:6px"></span>{escaped_table}</td>
  <td>{}</td>
  <td>{size_str}</td>
  <td style="min-width:120px">{table_bar}</td>
  <td style="font-size:12px">{oldest}</td>
  <td style="font-size:12px">{newest}</td>
  <td style="font-size:12px">{reuse}</td>
  <td style="font-size:12px">{state_reuse}</td>
  <td style="font-size:12px">{access_count}</td>
  <td style="font-size:12px">{zero_access}</td>
  <td style="font-size:11px;color:#64748b">{size_breakdown}</td>
</tr>"#,
            ts.blob_count,
        ));
    }

    let table_count = sorted_tables.len();
    let table1_html = if table_count == 0 {
        String::new()
    } else {
        format!(
            r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Table Details ({table_count})</h3>
  <div style="overflow-x:auto">
  <table style="min-width:max-content">
  <thead><tr>
    <th>Table</th><th>Blobs</th><th>Total Size</th><th>Usage</th><th>Oldest Access</th><th>Newest Access</th><th>Reuse Age (p50)</th><th title="STATE blobs, primary timestamp only">State Reuse Age (p50)</th><th>Access Count (p50)</th><th>Zero Access</th><th>Blobs by Size</th>
  </tr></thead>
  <tbody>{table_rows}</tbody>
  </table>
  </div>
</div>"#,
        )
    };

    // ── Table 2: Aggregated top-K hotspots across all tables, sorted by total_size descending ──
    struct HotspotRow {
        table: String,
        root: String,
        blob_count: u64,
        total_size: u64,
        user: String,
        table_total_size: u64,
        age_dist: hf3fs_client::Distribution,
        acc_dist: hf3fs_client::Distribution,
    }
    let mut hotspot_rows: Vec<HotspotRow> = Vec::new();
    for ts in &chain.table_stats {
        for h in &ts.hotspots {
            hotspot_rows.push(HotspotRow {
                table: ts.table.clone(),
                root: h.root.clone(),
                blob_count: h.blob_count,
                total_size: h.total_size,
                user: h.user.clone(),
                table_total_size: ts.total_size,
                age_dist: h.age_distribution.clone(),
                acc_dist: h.access_count_distribution.clone(),
            });
        }
    }
    hotspot_rows.sort_by(|a, b| b.total_size.cmp(&a.total_size));
    hotspot_rows.truncate(50);

    let hotspot_total: u64 = hotspot_rows.iter().map(|r| r.total_size).sum();
    let hotspot_count = hotspot_rows.len();
    let hotspot_total_str = components::format_bytes(hotspot_total);
    let mut hotspot_rows_json = String::from("[");
    for (i, hr) in hotspot_rows.iter().enumerate() {
        if i > 0 {
            hotspot_rows_json.push(',');
        }
        let color = table_color_map
            .get(hr.table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let escaped_table = components::html_escape(&hr.table);
        let table_cell_js = js_str(&format!(
            r#"<span style="display:inline-block;width:8px;height:8px;border-radius:2px;background:{};vertical-align:middle;margin-right:4px"></span>{}"#,
            color, escaped_table,
        ));
        let user_str = if hr.user.is_empty() {
            "—".to_string()
        } else {
            components::truncate_text(&hr.user, "is-user")
        };
        let user_str_js = js_str(&user_str);
        let size_str = components::format_bytes(hr.total_size);
        let hs_pct = if hr.table_total_size > 0 {
            hr.total_size as f64 / hr.table_total_size as f64 * 100.0
        } else {
            0.0
        };
        let pct_str = format!("{:.1}%", hs_pct);

        // Distribution hover popup.
        let fmt_age = |s: f32| -> String {
            let s = s as f64;
            if s >= 86400.0 {
                format!("{:.1}d", s / 86400.0)
            } else if s >= 3600.0 {
                format!("{:.1}h", s / 3600.0)
            } else if s >= 60.0 {
                format!("{:.1}m", s / 60.0)
            } else {
                format!("{:.1}s", s)
            }
        };
        let fmt_count = |v: f32| -> String { format!("{:.0}", v) };
        let dist_popup = format!(
            "<div class=\"gc-hs-popup\" style=\"display:none;position:fixed;background:white;border:1px solid #e2e8f0;border-radius:8px;padding:10px;box-shadow:0 4px 16px rgba(0,0,0,0.15);z-index:9999;font-size:11px\">\
<table style=\"width:auto;margin:0;box-shadow:none;border-radius:0;font-size:11px\">\
<tr style=\"background:#f8fafc\"><td></td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">min</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p25</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px;font-weight:600\">p50</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p75</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p90</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p99</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">max</td></tr>\
<tr style=\"background:#f8fafc\"><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">Age</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td></tr>\
<tr style=\"background:#f8fafc\"><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">Acc</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td></tr>\
</table></div>",
            fmt_age(hr.age_dist.min), fmt_age(hr.age_dist.p25), fmt_age(hr.age_dist.p50),
            fmt_age(hr.age_dist.p75), fmt_age(hr.age_dist.p90), fmt_age(hr.age_dist.p99), fmt_age(hr.age_dist.max),
            fmt_count(hr.acc_dist.min), fmt_count(hr.acc_dist.p25), fmt_count(hr.acc_dist.p50),
            fmt_count(hr.acc_dist.p75), fmt_count(hr.acc_dist.p90), fmt_count(hr.acc_dist.p99), fmt_count(hr.acc_dist.max),
        );
        let root_html = format!(
            r#"<span class="gc-hs-wrap" style="cursor:default"><span class="gc-hs-swatch" style="background:{color}" title="{escaped_table}"></span>{}{dist_popup}</span>"#,
            components::truncate_text(&hr.root, "is-root"),
        );
        let root_html_js = js_str(&root_html);

        hotspot_rows_json.push_str(&format!(
            r#"{{"rank":{},"root_html":"{}","table_html":"{}","user":"{}","blob_count":{},"total_size_str":"{}","pct":"{}","total_size_val":{}}}"#,
            i + 1,
            root_html_js,
            table_cell_js,
            user_str_js,
            hr.blob_count,
            size_str,
            pct_str,
            hr.total_size,
        ));
    }
    hotspot_rows_json.push(']');

    let hotspot_columns_json = concat!(
        r##"["##,
        r##"{"key":"rank","label":"#","type":"id"},"##,
        r##"{"key":"root_html","label":"Root Key","type":"html"},"##,
        r##"{"key":"table_html","label":"Table","type":"html","style":"white-space:nowrap"},"##,
        r##"{"key":"user","label":"User","type":"html","style":"white-space:nowrap"},"##,
        r##"{"key":"blob_count","label":"Blobs","type":"id"},"##,
        r##"{"key":"total_size_str","label":"Total Size","type":"text","style":"white-space:nowrap"},"##,
        r##"{"key":"pct","label":"% of Table","type":"text","style":"white-space:nowrap"},"##,
        r##"{"key":"total_size_val","label":"","type":"id","hidden":true}"##,
        r##"]"##,
    );

    let table2_html = if hotspot_count == 0 {
        String::new()
    } else {
        format!(
            r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Hotspot Roots ({hotspot_count}, {hotspot_total_str})</h3>
<script>window.__CT_CHAIN_HOTSPOTS__={{"columns":{hotspot_columns_json},"rows":{hotspot_rows_json},"cluster_prefix":"{cluster_prefix_js}","table_id":"chain_hotspots","defaultSort":"total_size_val","defaultSortDir":"desc","defaultPerPage":10}};</script>
<div id="ct-chain-hotspots" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
</div>"#,
            cluster_prefix_js = js_str(ctx.cluster_prefix),
            hotspot_columns_json = hotspot_columns_json,
            hotspot_rows_json = hotspot_rows_json,
            hotspot_count = hotspot_count,
            hotspot_total_str = hotspot_total_str,
        )
    };

    let content = format!(
        r#"<div class="header">
  <h1>{title}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to GC Status</a></div>
</div>
{info_table}
{error_section}
<div style="margin-top:16px"></div>
<div class="detail-grid">
  {table1_html}
  {table2_html}
</div>"#,
    );

    components::layout(ctx, &content)
}
