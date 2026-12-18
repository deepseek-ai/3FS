use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};
use crate::state::{GcNodeDiskStatus, StorageNodeSpaceInfo};

use super::common::*;

/// largest eviction.
pub(super) fn build_gc_summary(
    cluster_prefix: &str,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let mut total_chains = 0u32;
    let mut n_idle = 0u32;
    let mut n_listing = 0u32;
    let mut n_merging = 0u32;
    let mut n_evicting = 0u32;

    struct ChainRef {
        gc_node_id: u32,
        storage_node_id: u32,
        disk_index: u32,
        chain_id: u32,
    }

    let mut max_usage: Option<(f64, String, ChainRef)> = None; // (pct, size_str, ref)
    let mut oldest_scan: Option<(String, ChainRef)> = None; // (scan_start, ref)
    let mut max_eviction: Option<(u64, ChainRef)> = None; // (evicted_size, ref)

    for (&gc_nid, gcs) in gc_disk_status {
        for disk in &gcs.disks {
            for chain in &disk.chains {
                if !chain.is_local_head {
                    continue;
                }
                total_chains += 1;
                match chain.state.as_str() {
                    "LISTING" => n_listing += 1,
                    "MERGING" => n_merging += 1,
                    "EVICTING" => n_evicting += 1,
                    _ => n_idle += 1,
                }
                let cref = || ChainRef {
                    gc_node_id: gc_nid,
                    storage_node_id: disk.node_id,
                    disk_index: disk.disk_index,
                    chain_id: chain.chain_id,
                };
                // Track max usage using per-chain capacity_limit.
                let pct = chain_usage_pct(chain);
                if max_usage.as_ref().is_none_or(|(p, _, _)| pct > *p) {
                    max_usage = Some((pct, components::format_bytes(chain.total_size), cref()));
                }
                // Track oldest scan start.
                if !chain.scan_start_time.is_empty()
                    && oldest_scan
                        .as_ref()
                        .is_none_or(|(t, _)| chain.scan_start_time < *t)
                {
                    oldest_scan = Some((chain.scan_start_time.clone(), cref()));
                }
                // Track max eviction size.
                if chain.evicted_size > 0
                    && max_eviction
                        .as_ref()
                        .is_none_or(|(s, _)| chain.evicted_size > *s)
                {
                    max_eviction = Some((chain.evicted_size, cref()));
                }
            }
        }
    }

    let chain_link = |cr: &ChainRef| -> String {
        let disk_url = format!(
            "{}/gc/{}/disk/{}/{}",
            cluster_prefix, cr.gc_node_id, cr.storage_node_id, cr.disk_index
        );
        let chain_url = format!("{}/gc-chain/{}", cluster_prefix, cr.chain_id);
        let disk_label = components::disk_media_prefixed(
            crate::state::disk_media_at(space_info, cr.storage_node_id, cr.disk_index),
            &cr.disk_index.to_string(),
        );
        format!(
            r#"<a href="{disk_url}" class="id-link">{}/{}/{disk_label}</a> &mdash; <a href="{chain_url}" class="id-link">Chain {}</a>"#,
            cr.gc_node_id, cr.storage_node_id, cr.chain_id
        )
    };

    let usage_row = match &max_usage {
        Some((pct, size, cr)) => {
            let link = chain_link(cr);
            let (color, _, bg) = components::usage_colors(*pct);
            format!(
                r#"<div class="detail-row"><div class="label">Max Usage</div><div class="value">{link} &mdash; <span style="background:{bg};color:{color};padding:1px 8px;border-radius:4px;font-weight:600">{pct:.1}%</span> ({size})</div></div>"#,
            )
        }
        None => String::new(),
    };

    let scan_row = match &oldest_scan {
        Some((time, cr)) => {
            let link = chain_link(cr);
            let escaped = components::html_escape(time);
            format!(
                r#"<div class="detail-row"><div class="label">Oldest Scan</div><div class="value">{link} &mdash; {escaped}</div></div>"#,
            )
        }
        None => String::new(),
    };

    let eviction_row = match &max_eviction {
        Some((size, cr)) => {
            let link = chain_link(cr);
            format!(
                r#"<div class="detail-row"><div class="label">Max Eviction</div><div class="value">{link} &mdash; {}</div></div>"#,
                components::format_bytes(*size)
            )
        }
        None => String::new(),
    };

    let state_pills = format!(
        r#"<span style="display:inline-flex;align-items:center;gap:3px;margin-right:10px"><span style="display:inline-block;width:8px;height:8px;border-radius:50%;background:#94a3b8"></span>Idle {n_idle}</span><span style="display:inline-flex;align-items:center;gap:3px;margin-right:10px"><span style="display:inline-block;width:8px;height:8px;border-radius:50%;background:#22c55e"></span>Listing {n_listing}</span><span style="display:inline-flex;align-items:center;gap:3px;margin-right:10px"><span style="display:inline-block;width:8px;height:8px;border-radius:50%;background:#22c55e"></span>Merging {n_merging}</span><span style="display:inline-flex;align-items:center;gap:3px"><span style="display:inline-block;width:8px;height:8px;border-radius:50%;background:#f59e0b"></span>Evicting {n_evicting}</span>"#,
    );

    format!(
        r#"<div class="detail-card">
  <h3>GC Summary</h3>
  <div class="detail-row"><div class="label">Total Chains</div><div class="value">{total_chains}</div></div>
  <div class="detail-row"><div class="label">Chain States</div><div class="value" style="font-size:12px">{state_pills}</div></div>
  {usage_row}
  {scan_row}
  {eviction_row}
</div>"#,
    )
}

/// Render a per-table summary table aggregated across all local-head chains of
/// all GC workers.  Returns an empty string when there is no data.
pub(super) fn table_summary_section(
    cluster_prefix: &str,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
) -> String {
    // Accumulate per-table: total blob count, total size, max oldest_access_time,
    // and the location (gc node / storage node / disk / chain) that produced it.
    struct TableAgg {
        blob_count: u64,
        total_size: u64,
        /// Max oldest_access_time (string comparison works for ISO-8601 timestamps).
        max_oldest: String,
        /// Location of the chain that contributed the max oldest_access_time.
        max_oldest_gc_node_id: u32,
        max_oldest_storage_node_id: u32,
        max_oldest_disk_index: u32,
        max_oldest_chain_id: u32,
        /// Max newest_access_time across all chains.
        max_newest: String,
        /// Per-chain reuse-age distributions, aggregated for display.
        reuse_age_dists: Vec<hf3fs_client::Distribution>,
        /// Per-chain STATE primary-timestamp reuse-age distributions.
        state_reuse_age_dists: Vec<hf3fs_client::Distribution>,
        /// Per-chain access-count distributions (no `max > 0` filter: all-zero
        /// is a valid observation).
        access_count_dists: Vec<hf3fs_client::Distribution>,
        /// `Σ access_count_samples_i` (the merged zero ratio's weight).
        access_count_samples: u64,
        /// `Σ ratio_i · access_count_samples_i`, divided by the weight sum.
        zero_ratio_weighted: f64,
    }
    let mut agg: std::collections::BTreeMap<String, TableAgg> = std::collections::BTreeMap::new();
    for (&gc_nid, gcs) in gc_disk_status {
        for disk in &gcs.disks {
            for chain in &disk.chains {
                if !chain.is_local_head {
                    continue;
                }
                for ts in &chain.table_stats {
                    let entry = agg.entry(ts.table.clone()).or_insert(TableAgg {
                        blob_count: 0,
                        total_size: 0,
                        max_oldest: String::new(),
                        max_oldest_gc_node_id: 0,
                        max_oldest_storage_node_id: 0,
                        max_oldest_disk_index: 0,
                        max_oldest_chain_id: 0,
                        max_newest: String::new(),
                        reuse_age_dists: Vec::new(),
                        state_reuse_age_dists: Vec::new(),
                        access_count_dists: Vec::new(),
                        access_count_samples: 0,
                        zero_ratio_weighted: 0.0,
                    });
                    entry.blob_count += ts.blob_count;
                    entry.total_size += ts.total_size;
                    if ts.reuse_age_distribution.max > 0.0 {
                        entry
                            .reuse_age_dists
                            .push(ts.reuse_age_distribution.clone());
                    }
                    if ts.state_reuse_age_distribution.max > 0.0 {
                        entry
                            .state_reuse_age_dists
                            .push(ts.state_reuse_age_distribution.clone());
                    }
                    entry
                        .access_count_dists
                        .push(ts.access_count_distribution.clone());
                    entry.access_count_samples += ts.access_count_samples;
                    entry.zero_ratio_weighted +=
                        f64::from(ts.zero_access_count_ratio) * ts.access_count_samples as f64;
                    if !ts.oldest_access_time.is_empty() && ts.oldest_access_time > entry.max_oldest
                    {
                        entry.max_oldest = ts.oldest_access_time.clone();
                        entry.max_oldest_gc_node_id = gc_nid;
                        entry.max_oldest_storage_node_id = disk.node_id;
                        entry.max_oldest_disk_index = disk.disk_index;
                        entry.max_oldest_chain_id = chain.chain_id;
                    }
                    if !ts.newest_access_time.is_empty() && ts.newest_access_time > entry.max_newest
                    {
                        entry.max_newest = ts.newest_access_time.clone();
                    }
                }
            }
        }
    }

    if agg.is_empty() {
        return String::new();
    }

    // Assign colors to table names (same palette as the bar charts).
    let table_color_map: std::collections::HashMap<&str, &str> = agg
        .keys()
        .enumerate()
        .map(|(i, t)| (t.as_str(), TABLE_COLORS[i % TABLE_COLORS.len()]))
        .collect();

    let now = chrono::Local::now().naive_local();

    let mut rows = String::new();
    for (table, ta) in &agg {
        let color = table_color_map
            .get(table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let escaped_table = components::html_escape(table);
        let size_str = components::format_bytes(ta.total_size);
        let oldest_str = if ta.max_oldest.is_empty() {
            r#"<span style="color:#94a3b8">—</span>"#.to_string()
        } else {
            let chain_url = format!("{}/gc-chain/{}", cluster_prefix, ta.max_oldest_chain_id);
            let escaped_time = components::html_escape(&ta.max_oldest);
            let tooltip = format!("from chain {}", ta.max_oldest_chain_id,);
            format!(r#"<a href="{chain_url}" class="id-link" title="{tooltip}">{escaped_time}</a>"#,)
        };
        // Compute max blob age from the max oldest access time.
        let age_str = if ta.max_oldest.is_empty() {
            r#"<span style="color:#94a3b8">—</span>"#.to_string()
        } else {
            // Parse "YYYY-MM-DD HH:MM:SS.mmm" (local time).
            let parsed =
                chrono::NaiveDateTime::parse_from_str(&ta.max_oldest, "%Y-%m-%d %H:%M:%S%.f")
                    .or_else(|_| {
                        chrono::NaiveDateTime::parse_from_str(&ta.max_oldest, "%Y-%m-%d %H:%M:%S")
                    });
            match parsed {
                Ok(dt) => {
                    let age_secs = (now - dt).num_seconds().max(0) as f64;
                    let age_days = age_secs / 86400.0;
                    format!("{:.1} days", age_days)
                }
                Err(_) => r#"<span style="color:#94a3b8">—</span>"#.to_string(),
            }
        };
        let newest_str = if ta.max_newest.is_empty() {
            r#"<span style="color:#94a3b8">—</span>"#.to_string()
        } else {
            components::html_escape(&ta.max_newest)
        };
        // Reuse age (accessTime - createTime) aggregated across chains; shows
        // p50 with a hover popup containing the full distribution.
        let reuse_str = render_reuse_age("Reuse", &agg_dist(&ta.reuse_age_dists));
        let state_reuse_str = render_reuse_age("State Reuse", &agg_dist(&ta.state_reuse_age_dists));
        // Access-count median and zero-access ratio.
        let access_count_str =
            render_access_count("Access Count", &agg_dist(&ta.access_count_dists));
        let zero_ratio = if ta.access_count_samples > 0 {
            (ta.zero_ratio_weighted / ta.access_count_samples as f64) as f32
        } else {
            0.0
        };
        let zero_access_str = render_zero_ratio(zero_ratio);
        rows.push_str(&format!(
            r#"<tr>
  <td style="white-space:nowrap"><span style="display:inline-block;width:10px;height:10px;border-radius:2px;background:{color};vertical-align:middle;margin-right:6px"></span>{escaped_table}</td>
  <td>{}</td>
  <td>{size_str}</td>
  <td style="font-size:12px;color:#64748b;white-space:nowrap">{oldest_str}</td>
  <td style="font-size:12px">{age_str}</td>
  <td style="font-size:12px;color:#64748b;white-space:nowrap">{newest_str}</td>
  <td style="font-size:12px;white-space:nowrap">{reuse_str}</td>
  <td style="font-size:12px;white-space:nowrap">{state_reuse_str}</td>
  <td style="font-size:12px;white-space:nowrap">{access_count_str}</td>
  <td style="font-size:12px;white-space:nowrap">{zero_access_str}</td>
</tr>"#,
            ta.blob_count,
        ));
    }

    let table_count = agg.len();
    format!(
        r#"<div class="detail-card">
<h3>Table Summary ({table_count})</h3>
<div style="overflow-x:auto">
<table>
<thead><tr>
  <th>Table</th><th>Total Blobs</th><th>Total Size</th><th>Oldest Access</th><th>Max Blob Age</th><th>Newest Access</th><th>Reuse Age (p50)</th><th>State Reuse Age (p50)</th><th>Access Count (p50)</th><th>Zero Access</th>
</tr></thead>
<tbody>{rows}</tbody>
</table>
</div>
</div>"#,
    )
}

// ---------------------------------------------------------------------------
// List page
// ---------------------------------------------------------------------------

pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    params: &HashMap<String, String>,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let base_url = format!("{}/gc", ctx.cluster_prefix);
    let current_path = components::full_query_path(&base_url, params);

    let mut gc_nodes: Vec<(u32, &hf3fs_client::NodeInfo)> = info
        .nodes
        .iter()
        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v))
        .filter(|(_, node)| matches!(node.node_type, hf3fs_client::NodeType::GcWorker))
        .collect();
    gc_nodes.sort_by_key(|(id, _)| *id);

    let total = gc_nodes.len();
    let failed = gc_nodes
        .iter()
        .filter(|(_, n)| matches!(n.status, hf3fs_client::NodeStatus::HeartbeatFailed))
        .count();

    // --- GC Workers CT table ---
    let cluster_prefix_js = js_str(ctx.cluster_prefix);
    let mut gc_rows_json = String::from("[");
    for (i, (node_id, node)) in gc_nodes.iter().enumerate() {
        let status_str = components::node_status_str(&node.status);
        let config_str = components::config_status_str(&node.config_status);
        let hostname = js_str(&node.app.hostname);
        let cfg_ver = node.config_version;

        let (disk_text, disk_usage_pct, state_pills) = match gc_disk_status.get(node_id) {
            Some(gcs) if !gcs.disks.is_empty() => {
                let total_cap: u64 = gcs.disks.iter().map(|d| d.disk_capacity).sum();
                let total_free: u64 = gcs.disks.iter().map(|d| d.disk_free).sum();
                let total_used = total_cap.saturating_sub(total_free);
                let pct = if total_cap > 0 {
                    total_used as f64 / total_cap as f64 * 100.0
                } else {
                    0.0
                };
                let total_chains: u32 = gcs.disks.iter().map(|d| d.total_chains).sum();
                let text = format!("{} disks · {} chains", gcs.disks.len(), total_chains);
                (js_str(&text), pct, js_str(&chain_state_pills(gcs)))
            }
            Some(gcs) if gcs.last_error.is_some() => {
                let err = js_str(&format!(
                    "<span style=\"color:#ef4444\">{}</span>",
                    components::html_escape(gcs.last_error.as_deref().unwrap_or(""))
                ));
                (err, 0.0, String::new())
            }
            _ => (
                js_str("<span style=\"color:#94a3b8\">polling…</span>"),
                0.0,
                String::new(),
            ),
        };

        if i > 0 {
            gc_rows_json.push(',');
        }
        gc_rows_json.push_str(&format!(
            r#"{{"node_id":{node_id},"hostname":"{hostname}","status":"{status_str}","config_ver":{cfg_ver},"config_status":"{config_str}","disk_summary":"{disk_text}","disk_usage":{disk_usage_pct:.1},"chain_states":"{state_pills}"}}"#,
        ));
    }
    gc_rows_json.push(']');

    let gc_columns_json = concat!(
        r#"["#,
        r#"{"key":"node_id","label":"Node ID","type":"link","entity":"nodes"},"#,
        r#"{"key":"hostname","label":"Hostname","type":"hostnodelink"},"#,
        r#"{"key":"status","label":"Status","type":"enum","values":["PRIMARY_MGMTD","HEARTBEAT_CONNECTED","HEARTBEAT_CONNECTING","HEARTBEAT_FAILED","DISABLED"]},"#,
        r#"{"key":"config_ver","label":"Config Ver","type":"id"},"#,
        r#"{"key":"config_status","label":"Config Status","type":"enum","values":["NORMAL","DIRTY","FAILED","UNKNOWN","STALE"]},"#,
        r#"{"key":"disk_summary","label":"Disk Summary","type":"html"},"#,
        r#"{"key":"disk_usage","label":"Disk Usage","type":"bar"},"#,
        r#"{"key":"chain_states","label":"Chain States","type":"html"}"#,
        r#"]"#,
    );

    // --- GC Summary card: scan all local-head chains for global stats ---
    let gc_summary = build_gc_summary(ctx.cluster_prefix, gc_disk_status, space_info);

    // --- Active Chains CT table (non-idle chains across all GC workers) ---
    let gc_entries_all: Vec<(u32, &GcNodeDiskStatus)> = gc_disk_status
        .iter()
        .map(|(&nid, gcs)| (nid, gcs))
        .collect();
    let mut active_rows = collect_active_chains(ctx.cluster_prefix, &gc_entries_all, space_info);
    active_rows.sort_by(|a, b| a.scan_start.cmp(&b.scan_start));

    let mut active_rows_json = String::from("[");
    for (i, ac) in active_rows.iter().enumerate() {
        if i > 0 {
            active_rows_json.push(',');
        }
        active_rows_json.push_str(&format!(
            r#"{{"chain_id":{},"state":"{}","state_badge":"{}","capacity_limit":{},"total_size":{},"usage_pct":{:.1},"usage_bar":"{}","total_blobs":{},"scan_start":"{}","durations":"{}","eviction":"{}","disk":"{}","error":"{}","scan_start_sort":"{}"}}"#,
            ac.chain_id,
            js_str(&ac.state),
            js_str(&ac.state_badge),
            ac.capacity_limit,
            ac.total_size,
            ac.usage_pct,
            js_str(&ac.usage_bar),
            ac.total_blobs,
            js_str(&ac.scan_start),
            js_str(&ac.durations),
            js_str(&ac.eviction),
            js_str(&ac.disk_link),
            js_str(&ac.error),
            js_str(&ac.scan_start),
        ));
    }
    active_rows_json.push(']');

    let active_columns_json = concat!(
        r#"["#,
        r#"{"key":"chain_id","label":"Chain ID","type":"link","entity":"gc-chain"},"#,
        r#"{"key":"state_badge","label":"State","type":"html"},"#,
        r#"{"key":"capacity_limit","label":"Capacity","type":"bytes"},"#,
        r#"{"key":"total_size","label":"Used Size","type":"bytes"},"#,
        r#"{"key":"usage_bar","label":"Usage","type":"html"},"#,
        r#"{"key":"total_blobs","label":"Blobs","type":"id"},"#,
        r#"{"key":"scan_start","label":"Scan Start","type":"text"},"#,
        r#"{"key":"durations","label":"Durations (L/M/E)","type":"text"},"#,
        r#"{"key":"eviction","label":"Eviction","type":"text"},"#,
        r#"{"key":"disk","label":"Disk","type":"html"},"#,
        r#"{"key":"error","label":"Error","type":"html"},"#,
        r#"{"key":"state","label":"","type":"enum","values":["LISTING","MERGING","EVICTING"],"hidden":true},"#,
        r#"{"key":"usage_pct","label":"","type":"id","hidden":true},"#,
        r#"{"key":"scan_start_sort","label":"","type":"text","hidden":true}"#,
        r#"]"#,
    );

    let active_count = active_rows.len();

    // Chain-level error table across all GC workers.
    let gc_entries: Vec<(u32, &GcNodeDiskStatus)> = gc_disk_status
        .iter()
        .map(|(&nid, gcs)| (nid, gcs))
        .collect();
    let error_table = chain_errors_table(ctx.cluster_prefix, &gc_entries, space_info);

    // Per-table summary: aggregate table_stats from all local-head chains.
    let table_summary = table_summary_section(ctx.cluster_prefix, gc_disk_status);

    // ── Aggregated Hotspot Roots: collect hotspots from all local-head chains,
    //     merge by (table, root) key across chains, show top 50 ──
    // key=(table, root) -> (blob_count, total_size, user, age_dists, acc_dists)
    type RootAgg = (
        u64,
        u64,
        String,
        Vec<hf3fs_client::Distribution>,
        Vec<hf3fs_client::Distribution>,
    );
    let mut root_agg: HashMap<(String, String), RootAgg> = HashMap::new();
    // key=(table, root, chain_id) -> total_size contributed by this root in this chain
    let mut root_chain_sizes: HashMap<(String, String, u32), u64> = HashMap::new();
    for gcs in gc_disk_status.values() {
        for disk in &gcs.disks {
            for chain in &disk.chains {
                if !chain.is_local_head {
                    continue;
                }
                for ts in &chain.table_stats {
                    for h in &ts.hotspots {
                        let key = (ts.table.clone(), h.root.clone());
                        let entry = root_agg
                            .entry(key)
                            .or_insert_with(|| (0u64, 0u64, h.user.clone(), vec![], vec![]));
                        entry.0 += h.blob_count;
                        entry.1 += h.total_size;
                        if !h.user.is_empty() && entry.2.is_empty() {
                            entry.2 = h.user.clone();
                        }
                        entry.3.push(h.age_distribution.clone());
                        entry.4.push(h.access_count_distribution.clone());
                        let chain_key = (ts.table.clone(), h.root.clone(), chain.chain_id);
                        *root_chain_sizes.entry(chain_key).or_default() += h.total_size;
                    }
                }
            }
        }
    }

    // Sort aggregated roots by total_size descending, take top 50.
    let mut sorted_roots: Vec<(&(String, String), &RootAgg)> = root_agg.iter().collect();
    let roots_total = sorted_roots.len();
    sorted_roots.sort_by(|a, b| b.1 .1.cmp(&a.1 .1));
    let top_n = sorted_roots.len().min(50);
    sorted_roots.truncate(top_n);

    // Helper to compute aggregated distribution: see common::agg_dist (mean of
    // every percentile, max of maxima).
    let mut agg_age: HashMap<&(String, String), hf3fs_client::Distribution> = HashMap::new();
    let mut agg_acc: HashMap<&(String, String), hf3fs_client::Distribution> = HashMap::new();
    for (key, entry) in &sorted_roots {
        agg_age.insert(key, agg_dist(&entry.3));
        agg_acc.insert(key, agg_dist(&entry.4));
    }

    // Build a color map for tables.
    let hotspot_table_color_map: HashMap<&str, &str> = sorted_roots
        .iter()
        .map(|((table, _), _)| table.as_str())
        .collect::<std::collections::BTreeSet<_>>()
        .into_iter()
        .enumerate()
        .map(|(i, t)| (t, TABLE_COLORS[i % TABLE_COLORS.len()]))
        .collect();

    let mut hotspot_rows_json = String::from("[");
    for (i, ((table, root), (blob_count, total_size, user, _, _))) in
        sorted_roots.iter().enumerate()
    {
        if i > 0 {
            hotspot_rows_json.push(',');
        }
        let color = hotspot_table_color_map
            .get(table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let escaped_table_name = js_str(&components::html_escape(table));
        let table_cell = format!(
            r#"<span style="display:inline-block;width:8px;height:8px;border-radius:2px;background:{};vertical-align:middle;margin-right:4px"></span>{}"#,
            color, escaped_table_name,
        );
        let table_cell_js = js_str(&table_cell);

        // Distribution hover popup.
        let default_dist = hf3fs_client::Distribution::default();
        let key_ref = &(table.clone(), root.clone());
        let ad = agg_age.get(key_ref).unwrap_or(&default_dist);
        let cd = agg_acc.get(key_ref).unwrap_or(&default_dist);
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
            fmt_age(ad.min), fmt_age(ad.p25), fmt_age(ad.p50), fmt_age(ad.p75), fmt_age(ad.p90), fmt_age(ad.p99), fmt_age(ad.max),
            fmt_count(cd.min), fmt_count(cd.p25), fmt_count(cd.p50), fmt_count(cd.p75), fmt_count(cd.p90), fmt_count(cd.p99), fmt_count(cd.max),
        );
        let escaped_table = components::html_escape(table);
        let root_key_html = format!(
            r#"<span class="gc-hs-wrap" style="cursor:default"><span class="gc-hs-swatch" style="background:{color}" title="{escaped_table}"></span><span class="gc-hs-table">{escaped_table}</span>{}{dist_popup}</span>"#,
            components::truncate_text(root, "is-root"),
        );
        let escaped_root_html = js_str(&root_key_html);
        let user_str = if user.is_empty() {
            "—".to_string()
        } else {
            components::truncate_text(user, "is-user")
        };
        let user_str_js = js_str(&user_str);
        let size_str = components::format_bytes(*total_size);
        let escaped_root = js_str(root);

        // Top chains for this root: collect and sort by total_size descending.
        let mut chain_sizes: Vec<(u32, u64)> = root_chain_sizes
            .iter()
            .filter(|((t, r, _), _)| *t == **table && *r == **root)
            .map(|((_, _, cid), sz)| (*cid, *sz))
            .collect();

        chain_sizes.sort_by(|a, b| b.1.cmp(&a.1));
        let chain_total = chain_sizes.len();
        let mut chains_html = String::new();
        for (j, (cid, csz)) in chain_sizes.iter().enumerate() {
            if j > 0 {
                chains_html.push_str(", ");
            }
            if j == 3 {
                chains_html.push_str(&format!(
                    "<span id=\"gc-hs-extra-{i}\" style=\"display:none\">",
                ));
            }
            let c_url = format!("{}/gc-chain/{}", ctx.cluster_prefix, cid);
            let c_size = components::format_bytes(*csz);
            chains_html.push_str(&format!(
                "<a href=\"{c_url}\" class=\"id-link\">{cid}</a> <span style=\"color:#94a3b8;font-size:11px\">({c_size})</span>",
            ));
        }
        if chain_total > 3 {
            chains_html.push_str("</span>");
            chains_html.push_str(&format!(
                " <a href=\"#\" class=\"id-link\" style=\"font-size:11px\" onclick=\"var e=document.getElementById(&#39;gc-hs-extra-{i}&#39;);var s=this;s.style.display=&#39;none&#39;;e.style.display=&#39;&#39;;document.getElementById(&#39;gc-hs-col-{i}&#39;).style.display=&#39;&#39;;return false\">+{n} more</a>",
                n = chain_total - 3,
            ));
            chains_html.push_str(&format!(
                "<span id=\"gc-hs-col-{i}\" style=\"display:none\"> <a href=\"#\" class=\"id-link\" style=\"font-size:11px\" onclick=\"var e=document.getElementById(&#39;gc-hs-extra-{i}&#39;);e.style.display=&#39;none&#39;;var c=this.parentElement;c.style.display=&#39;none&#39;;var b=c.previousElementSibling;if(b)b.style.display=&#39;&#39;;return false\">collapse</a></span>",
            ));
        }
        let chains_js = js_str(&chains_html);

        hotspot_rows_json.push_str(&format!(
            r#"{{"rank":{},"root_html":"{}","blob_count":{},"total_size":{},"total_size_str":"{}","table_html":"{}","chains_html":"{}","user":"{}","root_raw":"{}","total_size_val":{}}}"#,
            i + 1,
            escaped_root_html,
            blob_count,
            total_size,
            size_str,
            table_cell_js,
            chains_js,
            user_str_js,
            escaped_root,
            total_size,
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
        r##"{"key":"chains_html","label":"Chains","type":"html"},"##,
        r##"{"key":"root_raw","label":"","type":"text","hidden":true},"##,
        r##"{"key":"total_size_val","label":"","type":"id","hidden":true}"##,
        r##"]"##,
    );

    let hotspot_count = sorted_roots.len();
    let hotspot_heading = if roots_total > hotspot_count {
        format!("Hotspot Roots (top {hotspot_count} of {roots_total})")
    } else {
        format!("Hotspot Roots ({hotspot_count})")
    };

    let failed_banner = if failed > 0 {
        format!(
            r#"<div style="background:#fee2e2;color:#991b1b;padding:10px 16px;border-radius:8px;border:1px solid #fca5a5;margin-bottom:16px;font-weight:600;font-size:13px">{failed} of {total} GC workers failed</div>"#,
        )
    } else {
        String::new()
    };

    let content = format!(
        r#"{failed_banner}
<div class="detail-grid gc-summary-grid">
{gc_summary}
{table_summary}
</div>
<h3 style="margin-top:24px">{hotspot_heading}</h3>
<script>window.__CT_GC_HOTSPOTS__={{"columns":{hotspot_columns_json},"rows":{hotspot_rows_json},"cluster_prefix":"{cluster_prefix_js}","table_id":"gc_hotspots","emptyMessage":"No hotspot roots found.","defaultSort":"total_size_val","defaultSortDir":"desc","defaultPerPage":10}};</script>
<div id="ct-gc-hotspots" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
<h3 style="margin-top:24px">Active Chains ({active_count})</h3>
<script>window.__CT_GC_ACTIVE__={{"columns":{active_columns_json},"rows":{active_rows_json},"cluster_prefix":"{cluster_prefix_js}","table_id":"gc_active","emptyMessage":"No active chains.","defaultSort":"scan_start_sort","defaultSortDir":"asc","defaultPerPage":10}};</script>
<div id="ct-gc-active" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
<h3 style="margin-top:24px">GC Workers ({total})</h3>
<script>window.__CT_GC_WORKERS__={{"columns":{gc_columns_json},"rows":{gc_rows_json},"cluster_prefix":"{cluster_prefix_js}","table_id":"gc_workers","emptyMessage":"No GC workers found."}};</script>
<div id="ct-gc-workers" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
<div style="margin-top:16px"></div>
{error_table}"#,
    );

    let ctx = LayoutContext {
        current_path: &current_path,
        ..ctx.clone()
    };
    components::layout(&ctx, &content)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gc_list_page_shows_media_before_disk_indexes() {
        let mut info = RoutingInfo::default();
        info.nodes.insert(
            "1".to_string(),
            hf3fs_client::NodeInfo {
                node_type: hf3fs_client::NodeType::GcWorker,
                ..Default::default()
            },
        );
        let gcs = HashMap::from([(
            1u32,
            GcNodeDiskStatus {
                disks: vec![hf3fs_client::GcDiskStatus {
                    node_id: 4,
                    disk_index: 1,
                    chains: vec![hf3fs_client::GcChainSummary {
                        chain_id: 9,
                        is_local_head: true,
                        state: "LISTING".into(),
                        last_error: "boom".into(),
                        last_error_time: "2026-12-10 12:00:00".into(),
                        capacity_limit: 100,
                        total_size: 10,
                        ..Default::default()
                    }],
                    ..Default::default()
                }],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let space = HashMap::from([(
            4u32,
            StorageNodeSpaceInfo {
                disks: vec![
                    hf3fs_client::SpaceInfo::default(),
                    hf3fs_client::SpaceInfo {
                        media_type: hf3fs_client::DiskMediaType::HDD,
                        ..Default::default()
                    },
                ],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let ctx = LayoutContext {
            title: "GC Status",
            active_page: "gc",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/gc",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        };
        let html = list_page(&ctx, &info, &HashMap::new(), &gcs, &space);
        assert!(html.contains("media-badge is-hdd"));
        assert!(html.contains("gc/1/disk/4/1"));
    }
}

// ---------------------------------------------------------------------------
