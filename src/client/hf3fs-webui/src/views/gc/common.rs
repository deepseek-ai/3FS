use crate::components::{self, LayoutContext};
use crate::state::{GcNodeDiskStatus, StorageNodeSpaceInfo};
use std::collections::HashMap;

/// JSON-escape a string for embedding in a JS string literal.
pub(super) fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
        .replace('<', "\\u003c")
        .replace('>', "\\u003e")
}

/// Format a duration in seconds into a compact human-readable string
/// (e.g. "1.5d", "2.0h", "30.0m", "5.0s").
pub(super) fn fmt_age_secs(s: f32) -> String {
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
}

/// Aggregate a set of TDigest-summary distributions into a single one by
/// averaging each percentile and taking the max of the maxima.  Used when
/// combining per-chain distributions into a global view.  This is an
/// approximation (a true TDigest merge is not available in the frontend).
pub(super) fn agg_dist(dists: &[hf3fs_client::Distribution]) -> hf3fs_client::Distribution {
    if dists.is_empty() {
        return hf3fs_client::Distribution::default();
    }
    let n = dists.len() as f32;
    let mut min = 0.0f32;
    let mut p25 = 0.0f32;
    let mut p50 = 0.0f32;
    let mut p75 = 0.0f32;
    let mut p90 = 0.0f32;
    let mut p99 = 0.0f32;
    let mut max = f32::MIN;
    for d in dists {
        min += d.min;
        p25 += d.p25;
        p50 += d.p50;
        p75 += d.p75;
        p90 += d.p90;
        p99 += d.p99;
        max = max.max(d.max);
    }
    hf3fs_client::Distribution {
        min: min / n,
        p25: p25 / n,
        p50: p50 / n,
        p75: p75 / n,
        p90: p90 / n,
        p99: p99 / n,
        max,
    }
}

/// Render a hover popup (`gc-hs-popup`) showing the full min/p25/.../p99/max of
/// a `Distribution`.  `label` is the leading row label; `fmt` formats each
/// value.  The returned HTML is meant to be embedded inside a `gc-hs-wrap`
/// element whose `onmouseenter`/`onmouseleave` handlers toggle visibility and
/// position the popup.
pub(super) fn render_dist_popup(
    label: &str,
    d: &hf3fs_client::Distribution,
    fmt: impl Fn(f32) -> String,
) -> String {
    format!(
        "<div class=\"gc-hs-popup\" style=\"display:none;position:fixed;background:white;border:1px solid #e2e8f0;border-radius:8px;padding:10px;box-shadow:0 4px 16px rgba(0,0,0,0.15);z-index:9999;font-size:11px\">\
<table style=\"width:auto;margin:0;box-shadow:none;border-radius:0;font-size:11px\">\
<tr style=\"background:#f8fafc\"><td></td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">min</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p25</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px;font-weight:600\">p50</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p75</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p90</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">p99</td><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">max</td></tr>\
<tr style=\"background:#f8fafc\"><td style=\"font-size:10px;color:#64748b;padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td><td style=\"padding:2px 8px\">{}</td></tr>\
</table></div>",
        components::html_escape(label),
        fmt(d.min),
        fmt(d.p25),
        fmt(d.p50),
        fmt(d.p75),
        fmt(d.p90),
        fmt(d.p99),
        fmt(d.max),
    )
}

/// Render a reuse-age median with the full distribution in a hover popup.
pub(super) fn render_reuse_age(label: &str, d: &hf3fs_client::Distribution) -> String {
    if d.max <= 0.0 {
        return r#"<span style="color:#94a3b8">—</span>"#.to_string();
    }
    format!(
        r#"<div class="gc-hs-wrap" style="display:inline-block;cursor:default">{} <span style="color:#94a3b8;font-size:10px">p50</span>{}</div>"#,
        fmt_age_secs(d.p50),
        render_dist_popup(label, d, fmt_age_secs),
    )
}

/// Format an access count as an integer (counts are not durations).
pub(super) fn fmt_access_count(v: f32) -> String {
    format!("{:.0}", v)
}

/// Render an access-count median with the full distribution in a hover popup.
///
/// The access-count distribution includes blobs that were never accessed, so an
/// all-zero distribution is a valid sample and is rendered as `0`; unlike
/// [`render_reuse_age`], a zero value must not be treated as "no data" (a table
/// row only exists when the table had scanned blobs).
pub(super) fn render_access_count(label: &str, d: &hf3fs_client::Distribution) -> String {
    format!(
        r#"<div class="gc-hs-wrap" style="display:inline-block;cursor:default">{} <span style="color:#94a3b8;font-size:10px">p50</span>{}</div>"#,
        fmt_access_count(d.p50),
        render_dist_popup(label, d, fmt_access_count),
    )
}

/// Render a zero-access blob ratio (`0.0..=1.0`) as a percentage with one
/// decimal, e.g. `0.5` → `50.0%`.
pub(super) fn render_zero_ratio(ratio: f32) -> String {
    format!("{:.1}%", ratio * 100.0)
}

/// Muted but distinguishable color palette for per-table usage bars and pie
/// charts.  Colors are spaced around the hue wheel with moderate saturation
/// so they are easy on the eyes while remaining clearly distinct.
pub(super) const TABLE_COLORS: &[&str] = &[
    "#5b8def", // soft blue
    "#ef8e5b", // soft orange
    "#6bc278", // soft green
    "#c47dd5", // soft purple
    "#e6c84d", // soft gold
    "#5bbfbf", // soft teal
    "#e57387", // soft rose
    "#8faa3b", // olive green
    "#7f8de0", // periwinkle
    "#d4956a", // soft brown
];

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

pub(super) fn usage_bar(usage_pct: f64) -> String {
    components::usage_bar(usage_pct)
}

/// Render compact chain-state pills (colored dots with counts).
/// Only non-zero states are shown.
pub(super) fn chain_state_pills(gcs: &GcNodeDiskStatus) -> String {
    let mut n_idle = 0u32;
    let mut n_listing = 0u32;
    let mut n_merging = 0u32;
    let mut n_evicting = 0u32;
    for c in gcs
        .disks
        .iter()
        .flat_map(|d| d.chains.iter())
        .filter(|c| c.is_local_head)
    {
        match c.state.as_str() {
            "LISTING" => n_listing += 1,
            "MERGING" => n_merging += 1,
            "EVICTING" => n_evicting += 1,
            _ => n_idle += 1,
        }
    }
    let mut out = String::new();
    for (label, n, color) in [
        ("Idle", n_idle, "#94a3b8"),
        ("Listing", n_listing, "#22c55e"),
        ("Merging", n_merging, "#22c55e"),
        ("Evicting", n_evicting, "#f59e0b"),
    ] {
        if n > 0 {
            use std::fmt::Write;
            let _ = write!(
                out,
                r#"<span style="display:inline-flex;align-items:center;gap:3px;margin-right:8px"><span style="display:inline-block;width:8px;height:8px;border-radius:50%;background:{color}"></span><span style="font-size:12px">{label} {n}</span></span>"#
            );
        }
    }
    out
}

/// Render a "Chain Errors" table from the given GC node disk status entries.
/// Returns an empty string when there are no chain errors.
pub(super) fn chain_errors_table(
    cluster_prefix: &str,
    gc_entries: &[(u32, &GcNodeDiskStatus)],
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    struct ChainError {
        gc_node_id: u32,
        storage_node_id: u32,
        disk_index: u32,
        chain_id: u32,
        error_time: String,
        error: String,
    }
    let mut chain_errors: Vec<ChainError> = Vec::new();
    for &(gc_nid, gcs) in gc_entries {
        for disk in &gcs.disks {
            for chain in &disk.chains {
                if chain.is_local_head && !chain.last_error.is_empty() {
                    chain_errors.push(ChainError {
                        gc_node_id: gc_nid,
                        storage_node_id: disk.node_id,
                        disk_index: disk.disk_index,
                        chain_id: chain.chain_id,
                        error_time: chain.last_error_time.clone(),
                        error: chain.last_error.clone(),
                    });
                }
            }
        }
    }
    if chain_errors.is_empty() {
        return String::new();
    }
    // Sort by error time descending (most recent first), then chain_id.
    chain_errors.sort_by(|a, b| {
        b.error_time
            .cmp(&a.error_time)
            .then_with(|| a.chain_id.cmp(&b.chain_id))
    });

    let error_count = chain_errors.len();
    let mut error_rows_json = String::from("[");
    for (i, ce) in chain_errors.iter().enumerate() {
        if i > 0 {
            error_rows_json.push(',');
        }
        let chain_url = format!("{}/gc-chain/{}", cluster_prefix, ce.chain_id);
        let chain_link = format!(
            r#"<a href="{chain_url}" class="id-link">{}</a>"#,
            ce.chain_id
        );
        let gc_url = format!("{}/gc/{}", cluster_prefix, ce.gc_node_id);
        let gc_link = format!(
            r#"<a href="{gc_url}" class="id-link">{}</a>"#,
            ce.gc_node_id
        );
        let disk_url = format!(
            "{}/gc/{}/disk/{}/{}",
            cluster_prefix, ce.gc_node_id, ce.storage_node_id, ce.disk_index
        );
        let disk_label = format!(
            "{}/{}",
            ce.storage_node_id,
            components::disk_media_prefixed(
                crate::state::disk_media_at(space_info, ce.storage_node_id, ce.disk_index),
                &ce.disk_index.to_string(),
            )
        );
        let disk_link = format!(r#"<a href="{disk_url}" class="id-link">{disk_label}</a>"#);
        let chain_id = ce.chain_id;
        let gc_node = ce.gc_node_id;
        let err_time = js_str(&components::html_escape(&ce.error_time));
        let err_text = js_str(&components::html_escape(&ce.error));
        let chain_link_js = js_str(&chain_link);
        let gc_link_js = js_str(&gc_link);
        let disk_link_js = js_str(&disk_link);
        error_rows_json.push_str(&format!(
            r#"{{"chain_id":{},"gc_node":{},"chain_link":"{}","gc_link":"{}","disk_link":"{}","error_time":"{}","error_text":"{}","error_time_sort":"{}"}}"#,
            chain_id,
            gc_node,
            chain_link_js,
            gc_link_js,
            disk_link_js,
            err_time,
            err_text,
            err_time,
        ));
    }
    error_rows_json.push(']');

    let error_cols_json = concat!(
        r##"["##,
        r##"{"key":"chain_link","label":"Chain ID","type":"html"},"##,
        r##"{"key":"gc_link","label":"GC Node","type":"html"},"##,
        r##"{"key":"disk_link","label":"Node/Disk","type":"html"},"##,
        r##"{"key":"error_time","label":"Error Time","type":"text","style":"font-size:12px;color:#64748b;white-space:nowrap"},"##,
        r##"{"key":"error_text","label":"Error","type":"text","style":"font-size:12px;color:#ef4444"},"##,
        r##"{"key":"error_time_sort","label":"","type":"text","hidden":true}"##,
        r##"]"##,
    );

    let prefix_js = js_str(cluster_prefix);
    format!(
        r#"<h3 style="margin-top:24px;color:#ef4444">Chain Errors ({error_count})</h3>
<script>window.__CT_GC_ERRORS__={{"columns":{error_cols_json},"rows":{error_rows_json},"cluster_prefix":"{prefix_js}","table_id":"gc_errors","defaultSort":"error_time_sort","defaultSortDir":"desc","defaultPerPage":10}};</script>
<div id="ct-gc-errors" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>"#
    )
}

pub(super) fn chain_pill(chain_id: u32, pct: f64, cluster_prefix: &str) -> String {
    let (_, fg, bg) = components::usage_colors(pct);
    let url = format!("{}/gc-chain/{}", cluster_prefix, chain_id);
    format!(
        r#"<a href="{url}" style="display:inline-block;background:{bg};color:{fg};border-radius:4px;padding:2px 7px;font-size:11px;font-weight:600;text-decoration:none;margin:2px">{chain_id} {pct:.1}%</a>"#,
    )
}

/// Compute chain usage % from a GcChainSummary using its per-chain capacity_limit.
pub(super) fn chain_usage_pct(chain: &hf3fs_client::GcChainSummary) -> f64 {
    if chain.capacity_limit == 0 {
        0.0
    } else {
        chain.total_size as f64 / chain.capacity_limit as f64 * 100.0
    }
}

pub(super) fn disk_table_rows(
    gc_node_id: u32,
    disks: &[hf3fs_client::GcDiskStatus],
    cluster_prefix: &str,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let mut rows = String::new();
    for disk in disks {
        let capacity = components::format_bytes(disk.disk_capacity);
        let free = components::format_bytes(disk.disk_free);
        let used = disk.disk_capacity.saturating_sub(disk.disk_free);
        let used_str = components::format_bytes(used);
        let usage_pct = if disk.disk_capacity > 0 {
            used as f64 / disk.disk_capacity as f64 * 100.0
        } else {
            0.0
        };
        let bar = usage_bar(usage_pct);
        let last_update = components::html_escape(&disk.last_update_time);
        let total_chains = disk.total_chains;
        let local_head = disk.local_head_chains;
        let node_id = disk.node_id;
        let disk_index = disk.disk_index;

        // Link disk_index to the disk detail page.
        // Key on (storage_node_id, disk_index) so that two storage nodes on the
        // same hostname with overlapping disk indices still produce distinct URLs.
        let detail_url = format!(
            "{}/gc/{}/disk/{}/{}",
            cluster_prefix, gc_node_id, node_id, disk_index
        );
        let disk_index_link = format!(r#"<a href="{detail_url}" class="id-link">{disk_index}</a>"#);
        let disk_index_link = components::disk_media_prefixed(
            crate::state::disk_media_at(space_info, node_id, disk_index),
            &disk_index_link,
        );

        // Top chains by usage, using per-chain capacity_limit.
        let mut top_chains: Vec<&hf3fs_client::GcChainSummary> = disk.chains.iter().collect();
        top_chains.sort_by(|a, b| {
            chain_usage_pct(b)
                .partial_cmp(&chain_usage_pct(a))
                .unwrap_or(std::cmp::Ordering::Equal)
        });
        top_chains.truncate(5);
        let pills: String = top_chains
            .iter()
            .map(|c| chain_pill(c.chain_id, chain_usage_pct(c), cluster_prefix))
            .collect();
        let more = if disk.chains.len() > 5 {
            format!(
                r#" <span style="font-size:11px;color:#94a3b8">+{} more</span>"#,
                disk.chains.len() - 5
            )
        } else {
            String::new()
        };
        let storage_url = format!("{}/nodes/{}", cluster_prefix, node_id);
        let storage_link = format!(r#"<a href="{storage_url}" class="id-link">{node_id}</a>"#);
        let ec_used = components::format_bytes(disk.ec_target_used_size);
        rows.push_str(&format!(
            r#"<tr>
  <td>{storage_link}</td>
  <td>{disk_index_link}</td>
  <td>{capacity}</td>
  <td>{used_str}</td>
  <td>{free}</td>
  <td style="min-width:120px">{bar}</td>
  <td style="font-size:12px">{ec_used}</td>
  <td>{total_chains}<span style="color:#94a3b8;font-size:11px"> ({local_head} local head)</span></td>
  <td style="font-size:12px">{last_update}</td>
  <td style="max-width:260px">{pills}{more}</td>
</tr>"#,
        ));
    }
    rows
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gc_disk_table_rows_show_media_before_disk_index() {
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
        let disks = vec![hf3fs_client::GcDiskStatus {
            node_id: 4,
            disk_index: 1,
            ..Default::default()
        }];
        let html = disk_table_rows(1, &disks, "/c", &space);
        assert!(html.contains(r#"class="media-with-label""#));
        assert!(html.contains(r#"class="media-badge is-hdd""#));
        assert!(html.contains(r#"<span><a href="/c/gc/1/disk/4/1" class="id-link">1</a></span>"#));

        let unknown = vec![hf3fs_client::GcDiskStatus {
            node_id: 9,
            disk_index: 0,
            ..Default::default()
        }];
        let html = disk_table_rows(1, &unknown, "/c", &space);
        assert!(!html.contains("media-badge"));
    }

    #[test]
    fn gc_chain_disk_links_show_media_before_disk_index() {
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
        let gcs = GcNodeDiskStatus {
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
        };
        let rows = collect_active_chains("/c", &[(1, &gcs)], &space);
        assert_eq!(rows.len(), 1);
        assert!(rows[0].disk_link.contains(r#"class="media-badge is-hdd""#));
        assert!(rows[0].disk_link.contains("4/"));

        let errors = chain_errors_table("/c", &[(1, &gcs)], &space);
        assert!(errors.contains("media-badge is-hdd"));
    }
}

// ---------------------------------------------------------------------------
// Shared Active Chain data collection
// ---------------------------------------------------------------------------

/// Pre-rendered fields for a single chain row.
#[derive(Clone)]
pub(super) struct ActiveChainRow {
    pub(super) chain_id: u32,
    pub(super) state: String,
    pub(super) state_badge: String,
    pub(super) capacity_limit: u64,
    pub(super) total_size: u64,
    pub(super) usage_pct: f64,
    pub(super) usage_bar: String,
    pub(super) total_blobs: u64,
    pub(super) scan_start: String,
    pub(super) durations: String,
    pub(super) eviction: String,
    pub(super) disk_link: String,
    pub(super) error: String,
}

/// Render a combined per-table usage bar showing each table's size as a
/// proportion of the chain capacity limit.  Includes an overall usage
/// percentage label to the right.
pub(super) fn render_table_capacity_bar(
    stats: &[hf3fs_client::GcTableStats],
    total_size: u64,
    capacity: u64,
    table_color_map: &std::collections::HashMap<&str, &str>,
) -> String {
    let overall_pct = if capacity > 0 {
        total_size as f64 / capacity as f64 * 100.0
    } else {
        0.0
    };
    if stats.is_empty() {
        return usage_bar(overall_pct);
    }
    let mut sorted = stats.to_vec();
    sorted.sort_by(|a, b| b.total_size.cmp(&a.total_size));

    // Build bar segments (no individual title — popup handles it).
    let mut blocks = String::new();
    for ts in &sorted {
        if ts.total_size == 0 {
            continue;
        }
        let color = table_color_map
            .get(ts.table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let pct_of_cap = if capacity > 0 {
            ts.total_size as f64 / capacity as f64 * 100.0
        } else {
            0.0
        };
        blocks.push_str(&format!(
            r#"<div style="width:{pct_of_cap:.2}%;background:{color};height:100%;opacity:0.85;flex-shrink:0"></div>"#,
        ));
    }

    // Build SVG pie chart + legend for hover popup.
    let pie_radius = 90.0f64;
    let cx = 100.0;
    let cy = 100.0;
    let mut svg_paths = String::new();
    let mut angle = 0.0f64;
    for ts in &sorted {
        if ts.total_size == 0 {
            continue;
        }
        let color = table_color_map
            .get(ts.table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let slice_pct = if total_size > 0 {
            ts.total_size as f64 / total_size as f64
        } else {
            0.0
        };
        let sweep = slice_pct * 360.0;
        if sweep < 0.01 {
            angle += sweep;
            continue;
        }
        let start_rad = angle.to_radians();
        let end_rad = (angle + sweep).to_radians();
        let x1 = cx + pie_radius * start_rad.sin();
        let y1 = cy - pie_radius * start_rad.cos();
        let x2 = cx + pie_radius * end_rad.sin();
        let y2 = cy - pie_radius * end_rad.cos();
        let large_arc = if sweep > 180.0 { 1 } else { 0 };
        svg_paths.push_str(&format!(
            r#"<path d="M{cx},{cy} L{x1:.2},{y1:.2} A{pie_radius},{pie_radius} 0 {large_arc},1 {x2:.2},{y2:.2} Z" fill="{color}" opacity="0.85"/>"#,
        ));
        angle += sweep;
    }
    let svg = format!(
        r#"<svg width="200" height="200" viewBox="0 0 200 200" style="flex-shrink:0">{svg_paths}</svg>"#,
    );

    // Build legend rows.
    let mut legend = String::new();
    for ts in &sorted {
        if ts.total_size == 0 {
            continue;
        }
        let color = table_color_map
            .get(ts.table.as_str())
            .copied()
            .unwrap_or("#94a3b8");
        let pct_of_total = if total_size > 0 {
            ts.total_size as f64 / total_size as f64 * 100.0
        } else {
            0.0
        };
        let pct_of_cap = if capacity > 0 {
            ts.total_size as f64 / capacity as f64 * 100.0
        } else {
            0.0
        };
        let oldest = if ts.oldest_access_time.is_empty() {
            String::new()
        } else {
            format!(
                r#"<div style="color:#94a3b8">oldest: {}</div>"#,
                components::html_escape(&ts.oldest_access_time)
            )
        };
        let newest = if ts.newest_access_time.is_empty() {
            String::new()
        } else {
            format!(
                r#"<div style="color:#94a3b8">newest: {}</div>"#,
                components::html_escape(&ts.newest_access_time)
            )
        };
        // Show general and primary-only STATE reuse age together. This legend
        // is already inside a hover popup, so lay out all percentiles inline.
        let mut reuse = String::new();
        for (label, d) in [
            ("reuse age", &ts.reuse_age_distribution),
            ("state reuse age", &ts.state_reuse_age_distribution),
        ] {
            if d.max > 0.0 {
                reuse.push_str(&format!(
                    r#"<div style="color:#94a3b8">{label}: min {}, p25 {}, p50 {}, p75 {}, p90 {}, p99 {}, max {}</div>"#,
                    fmt_age_secs(d.min),
                    fmt_age_secs(d.p25),
                    fmt_age_secs(d.p50),
                    fmt_age_secs(d.p75),
                    fmt_age_secs(d.p90),
                    fmt_age_secs(d.p99),
                    fmt_age_secs(d.max),
                ));
            }
        }
        let size_lines = if ts.blob_count_by_size.is_empty() {
            String::new()
        } else {
            let mut sizes: Vec<(&String, &u64)> = ts.blob_count_by_size.iter().collect();
            sizes.sort_by(|a, b| {
                a.0.parse::<u64>()
                    .unwrap_or(0)
                    .cmp(&b.0.parse::<u64>().unwrap_or(0))
            });
            let mut lines = String::new();
            for (size_str, count) in &sizes {
                let size_bytes = size_str.parse::<u64>().unwrap_or(0);
                let subtotal = size_bytes * **count;
                let sub_pct = if ts.total_size > 0 {
                    subtotal as f64 / ts.total_size as f64 * 100.0
                } else {
                    0.0
                };
                lines.push_str(&format!(
                    r#"<div style="color:#94a3b8;padding-left:12px">{} &times; {} = {}, {:.1}%</div>"#,
                    components::format_bytes(size_bytes),
                    count,
                    components::format_bytes(subtotal),
                    sub_pct
                ));
            }
            lines
        };
        legend.push_str(&format!(
            r#"<div style="display:flex;align-items:flex-start;gap:6px;margin-bottom:4px"><span style="display:inline-block;width:8px;height:8px;border-radius:2px;background:{color};margin-top:3px;flex-shrink:0"></span><div><div><strong>{}</strong> {} ({} blobs, {:.1}% of total, {:.1}% of cap)</div>{oldest}{newest}{reuse}{size_lines}</div></div>"#,
            components::html_escape(&ts.table),
            components::format_bytes(ts.total_size),
            ts.blob_count,
            pct_of_total,
            pct_of_cap,
        ));
    }

    let (pct_color, _, _) = components::usage_colors(overall_pct);
    format!(
        r#"<div class="gc-bar-wrap"><div style="display:flex;align-items:center;gap:6px"><div style="flex:1;display:flex;height:10px;background:#f1f5f9;border-radius:3px;overflow:hidden;min-width:120px">{blocks}</div><span style="font-size:11px;color:{pct_color};white-space:nowrap">{overall_pct:.1}%</span></div><div class="gc-bar-popup"><div style="display:flex;gap:12px;align-items:flex-start">{svg}<div style="font-size:11px;line-height:1.5;min-width:200px">{legend}</div></div></div></div>"#,
    )
}

/// Collect all non-idle local-head chains from the given GC node disk status
/// entries and return pre-rendered row data.
pub(super) fn collect_active_chains(
    cluster_prefix: &str,
    gc_entries: &[(u32, &GcNodeDiskStatus)],
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> Vec<ActiveChainRow> {
    // First pass: collect chains and gather all table names for color mapping.
    // Collect table names from ALL local-head chains (including idle) so that
    // the color assignment is consistent with the Table Summary section.
    struct RawEntry<'a> {
        gc_node_id: u32,
        storage_node_id: u32,
        disk_index: u32,
        chain: &'a hf3fs_client::GcChainSummary,
    }
    let mut entries: Vec<RawEntry> = Vec::new();
    let mut all_tables: Vec<String> = Vec::new();
    for &(gc_nid, gcs) in gc_entries {
        for disk in &gcs.disks {
            for chain in &disk.chains {
                if !chain.is_local_head {
                    continue;
                }
                for ts in &chain.table_stats {
                    all_tables.push(ts.table.clone());
                }
                if !matches!(chain.state.as_str(), "IDLE" | "") {
                    entries.push(RawEntry {
                        gc_node_id: gc_nid,
                        storage_node_id: disk.node_id,
                        disk_index: disk.disk_index,
                        chain,
                    });
                }
            }
        }
    }

    all_tables.sort_unstable();
    all_tables.dedup();

    let table_color_map: std::collections::HashMap<&str, &str> = all_tables
        .iter()
        .enumerate()
        .map(|(i, t)| (t.as_str(), TABLE_COLORS[i % TABLE_COLORS.len()]))
        .collect();

    // Second pass: build rows.
    entries
        .into_iter()
        .map(|e| {
            let c = e.chain;
            let pct = chain_usage_pct(c);
            let state_badge = match c.state.as_str() {
                "LISTING" => r#"<span class="badge green">Listing</span>"#.to_string(),
                "MERGING" => r#"<span class="badge green">Merging</span>"#.to_string(),
                "EVICTING" => r#"<span class="badge yellow">Evicting</span>"#.to_string(),
                other => format!(
                    r#"<span class="badge gray">{}</span>"#,
                    components::html_escape(other)
                ),
            };
            let durations = if !c.last_gc_time.is_empty() {
                format!(
                    "L:{}ms M:{}ms E:{}ms",
                    c.last_list_duration_ms, c.last_merge_duration_ms, c.last_gc_duration_ms
                )
            } else {
                String::new()
            };
            let eviction = if c.evicted_blobs > 0 {
                format!(
                    "{} evicted ({}), {} skipped",
                    c.evicted_blobs,
                    components::format_bytes(c.evicted_size),
                    c.skipped_blobs
                )
            } else {
                String::new()
            };
            let detail_url = format!(
                "{}/gc/{}/disk/{}/{}",
                cluster_prefix, e.gc_node_id, e.storage_node_id, e.disk_index
            );
            let disk_label = format!(
                "{}/{}",
                e.storage_node_id,
                components::disk_media_prefixed(
                    crate::state::disk_media_at(space_info, e.storage_node_id, e.disk_index),
                    &e.disk_index.to_string(),
                )
            );
            let disk_link = format!(
                r#"<a href="{detail_url}" class="id-link">{disk_label}</a>"#
            );
            let error = if !c.last_error.is_empty() {
                let err_text = components::html_escape(&c.last_error);
                let err_time = components::html_escape(&c.last_error_time);
                format!(
                    r#"<span style="color:#ef4444;font-size:11px" title="{err_text}">{err_time}</span>"#
                )
            } else {
                String::new()
            };
            let usage_bar_html =
                render_table_capacity_bar(&c.table_stats, c.total_size, c.capacity_limit, &table_color_map);

            ActiveChainRow {
                chain_id: c.chain_id,
                state: c.state.clone(),
                state_badge,
                capacity_limit: c.capacity_limit,
                total_size: c.total_size,
                usage_pct: pct,
                usage_bar: usage_bar_html,
                total_blobs: c.total_blobs,
                scan_start: c.scan_start_time.clone(),
                durations,
                eviction,
                disk_link,
                error,
            }
        })
        .collect()
}

pub(super) const CHAIN_TABLE_HEADER: &str = r#"<thead><tr>
  <th>Chain ID</th><th>State</th><th>Capacity</th><th>Used Size</th><th>Usage</th>
  <th>Blobs</th><th>Scan Start</th><th>Durations (L/M/E ms)</th><th>Eviction</th>
  <th>Disk</th><th>Error</th>
</tr></thead>"#;

/// Render chain rows as HTML `<tr>` elements (server-rendered, reused by
/// active chains section and anomaly tables on the list page).
pub(super) fn render_chain_rows_html(cluster_prefix: &str, rows: &[ActiveChainRow]) -> String {
    let mut html = String::new();
    for ac in rows {
        let chain_url = format!("{}/gc-chain/{}", cluster_prefix, ac.chain_id);
        let chain_link = format!(
            r#"<a href="{chain_url}" class="id-link">{}</a>"#,
            ac.chain_id
        );
        let cap_str = components::format_bytes(ac.capacity_limit);
        let size_str = components::format_bytes(ac.total_size);
        let total_blobs = if ac.total_blobs > 0 {
            ac.total_blobs.to_string()
        } else {
            String::new()
        };
        html.push_str(&format!(
            r#"<tr>
  <td>{chain_link}</td>
  <td>{}</td>
  <td style="font-size:12px">{cap_str}</td>
  <td>{size_str}</td>
  <td style="min-width:180px">{}</td>
  <td style="font-size:11px;color:#64748b">{total_blobs}</td>
  <td style="font-size:11px;color:#64748b;white-space:nowrap">{}</td>
  <td style="font-size:11px;color:#64748b;white-space:nowrap">{}</td>
  <td style="font-size:11px">{}</td>
  <td>{}</td>
  <td>{}</td>
</tr>"#,
            ac.state_badge,
            ac.usage_bar,
            components::html_escape(&ac.scan_start),
            ac.durations,
            ac.eviction,
            ac.disk_link,
            ac.error,
        ));
    }
    html
}

/// Render a server-side HTML table of non-idle (active) chains.
/// Used by the GC node detail page and the node detail page.
pub(super) fn active_chains_section(
    ctx: &LayoutContext,
    gc_node_id: u32,
    gcs: &GcNodeDiskStatus,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let mut active = collect_active_chains(ctx.cluster_prefix, &[(gc_node_id, gcs)], space_info);
    if active.is_empty() {
        return String::new();
    }

    // Sort by state priority (Evicting > Merging > Listing) then chain_id.
    active.sort_by(|a, b| {
        fn state_order(s: &str) -> u8 {
            match s {
                "EVICTING" => 0,
                "MERGING" => 1,
                "LISTING" => 2,
                _ => 3,
            }
        }
        state_order(&a.state)
            .cmp(&state_order(&b.state))
            .then_with(|| a.chain_id.cmp(&b.chain_id))
    });

    let rows = render_chain_rows_html(ctx.cluster_prefix, &active);

    let count = active.len();
    format!(
        r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Active Chains ({count})</h3>
  <div style="overflow-x:auto">
  <table style="min-width:max-content">
  {CHAIN_TABLE_HEADER}
  <tbody>{rows}</tbody>
  </table>
  </div>
</div>"#,
    )
}

// ---------------------------------------------------------------------------
// Disk detail page  — /gc/{gc_id}/disk/{disk_index}
