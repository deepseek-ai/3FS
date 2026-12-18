use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};
use crate::state::StorageNodeSpaceInfo;

type DiskBucketMarker = (usize, bool, bool);
type DiskBucketList = Vec<DiskBucketMarker>;
type DiskBucketMap = HashMap<String, (f64, DiskBucketList)>;
type DiskBucketViewEntry<'a> = (&'a str, f64, &'a DiskBucketList);

pub struct PageParams<'a> {
    pub ctx: &'a LayoutContext<'a>,
    pub info: &'a RoutingInfo,
    pub space_info: &'a HashMap<u32, StorageNodeSpaceInfo>,
    pub mapping_id: u32,
    pub bucket_size: usize,
    pub mode: &'a str,
    pub exclude_non_serving: bool,
    pub expected_capacity: Option<u64>,
    pub capacity_margin: f64,
    pub focus_bucket: Option<usize>,
    pub view: &'a str,
}

/// One row in the bucket overview table — emitted as JS-friendly JSON.
struct BucketRow {
    idx: usize,
    chain_start: usize, // 1-based, as in BalancedChainAllocator
    chain_end: usize,   // 1-based, inclusive
    disk_count: usize,
    max_pct: f64,
    min_pct: f64,
    avg_pct: f64,
    max_disk_label: String,
    min_disk_label: String,
}

/// Per-disk detail for the focused bucket drill-down view.
struct BucketDiskDetail {
    label: String,
    used_pct: f64,
    capacity: u64,
    free: u64,
    chain_ids: Vec<u32>,
}

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

/// Collect all (node_id, target_id, is_serving) tuples for the targets of the given chain IDs.
/// Always collects all targets; the caller decides how to filter.
fn collect_targets_for_chains(chain_ids: &[u32], info: &RoutingInfo) -> Vec<(u32, u64, bool)> {
    let mut result = Vec::new();
    for cid in chain_ids {
        if let Some(chain) = info.chains.get(&cid.to_string()) {
            for ct in &chain.targets {
                let is_serving = ct.public_state == hf3fs_client::PublicTargetState::Serving;
                if let Some(target) = info.targets.get(&ct.target_id.to_string()) {
                    if let Some(nid) = target.node_id {
                        result.push((nid, ct.target_id, is_serving));
                    }
                }
            }
        }
    }
    result
}

/// Render one compact heaviest/lightest disk line for a single category (CR or
/// EC): the representative disk label links to its storage node detail, and a
/// `+N` marker carries the full comma-separated label list in its title
/// tooltip instead of opening an absolute-positioned popup.
fn render_label_popup(disks: &[(f64, &str)], cluster_prefix: &str) -> String {
    let Some(&(_, label)) = disks.first() else {
        return String::new();
    };
    let escaped_label = components::html_escape(label);
    let node_id = label.split('/').next().unwrap_or("");
    let storage_url = format!("{}/storages/{}", cluster_prefix, node_id);
    let mut out = format!(
        r#"<a href="{storage_url}" class="ec-disk-link" title="{escaped_label}">{escaped_label}</a>"#,
    );
    if disks.len() > 1 {
        let all_labels = disks
            .iter()
            .map(|(_, l)| components::html_escape(l))
            .collect::<Vec<_>>()
            .join(", ");
        out.push_str(&format!(
            r#" <span class="ec-disk-more" title="{all_labels}">+{}</span>"#,
            disks.len() - 1,
        ));
    }
    out
}

/// Render a detailed disk table for a focused bucket.
fn render_focus_detail(
    bucket_idx: usize,
    bucket_rows: &[BucketRow],
    disks: &[BucketDiskDetail],
    _bucket_size: usize,
    cluster_prefix: &str,
) -> String {
    let row = match bucket_rows.iter().find(|r| r.idx == bucket_idx) {
        Some(r) => r,
        None => return String::new(),
    };
    if disks.is_empty() {
        return format!(
            r#"<h3 style="margin-top:24px">Bucket {bucket_idx} — Disks</h3>
<p style="color:#94a3b8;font-size:13px">No disks (or all filtered out).</p>"#,
        );
    }

    // Sort disks by used_pct descending
    let mut sorted: Vec<&BucketDiskDetail> = disks.iter().collect();
    sorted.sort_by(|a, b| {
        b.used_pct
            .partial_cmp(&a.used_pct)
            .unwrap_or(std::cmp::Ordering::Equal)
    });

    let mut rows_html = String::new();
    for (di, d) in sorted.iter().enumerate() {
        let (bar_color, _, _) = components::usage_colors(d.used_pct * 100.0);
        let cap_str = components::format_bytes(d.capacity);
        let free_str = components::format_bytes(d.free);
        let used_str = components::format_bytes(d.capacity.saturating_sub(d.free));
        let used_pct = d.used_pct * 100.0;

        let mut sorted_ids: Vec<u32> = d.chain_ids.clone();
        sorted_ids.sort();
        sorted_ids.dedup();

        let chain_cell = if sorted_ids.is_empty() {
            String::new()
        } else {
            let chain_link = |c: u32| -> String {
                format!(
                    r#"<a href="{cp}/chains/{c}" class="id-link">{c}</a>"#,
                    cp = cluster_prefix,
                )
            };
            if sorted_ids.len() <= 2 {
                let parts: Vec<String> = sorted_ids.iter().map(|c| chain_link(*c)).collect();
                parts.join(", ")
            } else {
                let visible: Vec<String> =
                    sorted_ids.iter().take(2).map(|c| chain_link(*c)).collect();
                let all_parts: Vec<String> = sorted_ids.iter().map(|c| chain_link(*c)).collect();
                let all_str = all_parts.join(", ");
                let popup_id = format!("chpop-{di}");
                let btn_id = format!("chbtn-{di}");
                format!(
                    r#"{visible_links} <button id="{btn_id}" class="id-link" style="font-size:11px;background:none;border:none;cursor:pointer;padding:0" onclick="var p=document.getElementById('{popup_id}');if(p.style.display==='none'||p.style.display===''){{p.style.display='block';this.textContent='- less'}}else{{p.style.display='none';this.textContent='+{n} more'}}">+{n} more</button><span id="{popup_id}" style="display:none;position:absolute;background:white;border:1px solid #e2e8f0;border-radius:6px;padding:6px 10px;box-shadow:0 4px 16px rgba(0,0,0,0.12);z-index:9999;max-width:420px;white-space:normal;font-size:11px">{all_str}</span>"#,
                    visible_links = visible.join(", "),
                    n = sorted_ids.len() - 2,
                )
            }
        };

        rows_html.push_str(&format!(
            r#"<tr>
  <td style="font-size:12px;font-family:monospace">{label}</td>
  <td>{used_pct:.1}% <span style="display:inline-block;width:60px;height:6px;background:#f1f5f9;border-radius:3px;overflow:hidden;vertical-align:middle;margin-left:4px"><span style="display:block;height:100%;width:{used_pct:.1}%;background:{bar_color};border-radius:3px"></span></span></td>
  <td>{cap_str}</td>
  <td>{used_str}</td>
  <td>{free_str}</td>
  <td style="font-size:11px;position:relative">{chain_cell}</td>
</tr>"#,
            label = components::html_escape(&d.label),
        ));
    }

    format!(
        r#"<h3 style="margin-top:24px">Bucket {bucket_idx} — Disk Details ({disk_count} disks)</h3>
<div style="font-size:11px;color:#94a3b8;margin-bottom:8px">
  CR Chains: {chain_start}-{chain_end} &middot; Max Used: {max_pct:.1}% &middot; Min Used: {min_pct:.1}% &middot; Avg: {avg_pct:.1}%
</div>
<table>
<thead><tr>
  <th>Node / Path</th>
  <th>Used %</th>
  <th>Capacity</th>
  <th>Used</th>
  <th>Free</th>
  <th>Chain IDs</th>
</tr></thead>
<tbody>{rows_html}</tbody>
</table>"#,
        disk_count = disks.len(),
        chain_start = row.chain_start,
        chain_end = row.chain_end,
        max_pct = row.max_pct * 100.0,
        min_pct = row.min_pct * 100.0,
        avg_pct = row.avg_pct * 100.0,
    )
}

/// Render a disk-centric table: each disk shows which buckets it appears in.
fn render_disk_view(disk_bucket_map: &DiskBucketMap) -> String {
    if disk_bucket_map.is_empty() {
        return r#"<p style="color:#94a3b8;font-size:13px">No disks (or all filtered out).</p>"#
            .to_string();
    }

    // Collect into sorted vec
    let mut disks: Vec<DiskBucketViewEntry<'_>> = disk_bucket_map
        .iter()
        .map(|(k, (pct, buckets))| (k.as_str(), *pct, buckets))
        .collect();
    disks.sort_by(|a, b| b.1.partial_cmp(&a.1).unwrap_or(std::cmp::Ordering::Equal));

    let mut rows_json = String::from("[");
    for (i, (label, pct, buckets)) in disks.iter().enumerate() {
        if i > 0 {
            rows_json.push(',');
        }
        let label_esc = js_str(label);
        let bucket_parts: Vec<String> = buckets
            .iter()
            .map(|(bi, cr, ec)| {
                let tag = match (cr, ec) {
                    (true, true) => "CR+EC",
                    (true, false) => "CR",
                    (false, true) => "EC",
                    _ => "-",
                };
                format!("{}({})", bi, tag)
            })
            .collect();
        let bucket_list = js_str(&bucket_parts.join(", "));
        rows_json.push_str(&format!(
            r#"{{"disk":"{label_esc}","used_pct":{:.4},"bucket_count":{},"bucket_list":"{bucket_list}"}}"#,
            pct * 100.0,
            buckets.len(),
        ));
    }
    rows_json.push(']');

    let columns_json = concat!(
        r#"["#,
        r#"{"key":"disk","label":"Disk","type":"text","style":"font-size:11px;font-family:monospace"},"#,
        r#"{"key":"used_pct","label":"Used %","type":"bar"},"#,
        r#"{"key":"bucket_count","label":" # Buckets","type":"id"},"#,
        r#"{"key":"bucket_list","label":"Buckets (type)","type":"text","style":"font-size:11px"}"#,
        r#"]"#,
    );

    let total_disks = disks.len();
    format!(
        r#"<h3 style="margin-top:24px">Disk → Bucket Mapping ({total_disks} disks)</h3>
<div style="font-size:11px;color:#94a3b8;margin-bottom:8px">Sorted by used % descending. Each entry shows bucket_id(CR|EC|CR+EC).</div>
<script>window.__CT_DISK_VIEW__={{"columns":{columns_json},"rows":{rows_json},"cluster_prefix":"","table_id":"disk_view","defaultSort":"bucket_count","defaultSortDir":"desc","defaultPerPage":20}};</script>
<div id="ct-disk-view" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>"#,
    )
}

/// Auto-detect the dominant disk capacity from all CR chain targets in this mapping.
/// Scans all CR chains → targets → space_info, returns (capacity, disk_count).
fn detect_dominant_capacity(
    cr_ct: &[u32],
    info: &RoutingInfo,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> Option<(u64, usize)> {
    let mut cap_counts: HashMap<u64, usize> = HashMap::new();
    for cid in cr_ct {
        if let Some(chain) = info.chains.get(&cid.to_string()) {
            for ct in &chain.targets {
                if let Some(target) = info.targets.get(&ct.target_id.to_string()) {
                    if let Some(nid) = target.node_id {
                        if let Some(si) = space_info.get(&nid) {
                            for disk in &si.disks {
                                if disk.target_ids.contains(&ct.target_id) && disk.capacity > 0 {
                                    *cap_counts.entry(disk.capacity).or_default() += 1;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    cap_counts.into_iter().max_by_key(|(_, count)| *count)
}

/// Build a query string for the focus link, preserving current parameters.
fn build_focus_qs(
    bucket_size: usize,
    mode: &str,
    exclude_non_serving: bool,
    expected_capacity: Option<u64>,
    capacity_margin: f64,
    focus_bucket: Option<usize>,
    view: &str,
) -> String {
    let mut parts = vec![
        format!("bucket_size={bucket_size}"),
        format!("mode={mode}"),
        format!("view={view}"),
    ];
    if exclude_non_serving {
        parts.push("exclude_non_serving=1".to_string());
    }
    if let Some(ec) = expected_capacity {
        parts.push(format!("expected_capacity={ec}"));
        parts.push(format!(
            "capacity_margin={}",
            (capacity_margin * 100.0) as u32
        ));
    }
    if let Some(fb) = focus_bucket {
        parts.push(format!("focus_bucket={fb}"));
    }
    parts.join("&")
}

/// Render a standalone error state for the bucket-space view inside the shared
/// layout (header with a back link + error box).
fn layout_error(ctx: &LayoutContext, mapping_id: u32, message_html: &str) -> String {
    let content = format!(
        r#"<div class="header">
  <h1>EC Mapping {mapping_id} — Bucket Space</h1>
  <div class="meta"><a href="{cluster_prefix}/ec-mappings/{mapping_id}" class="id-link">&larr; Back to EC Mapping</a></div>
</div>
<div class="error-box">{message_html}</div>"#,
        cluster_prefix = ctx.cluster_prefix,
    );
    components::layout(ctx, &content)
}

/// Render the bucket space analysis page for an EC mapping.
pub fn page(params: PageParams<'_>) -> String {
    let PageParams {
        ctx,
        info,
        space_info,
        mapping_id,
        bucket_size,
        mode,
        exclude_non_serving,
        expected_capacity,
        capacity_margin,
        focus_bucket,
        view,
    } = params;

    let m = match info.cr_ec_mappings.get(&mapping_id.to_string()) {
        Some(m) => m,
        None => {
            return layout_error(
                ctx,
                mapping_id,
                &format!("EC Mapping <strong>{mapping_id}</strong> not found in routing info."),
            );
        }
    };

    let k = m.encoding_args.data_fragments;
    let m_parity = m.encoding_args.parity_fragments;
    let ec_group_size = (k + m_parity) as usize;
    let cr_group_size = m.cr_group_size as usize;

    if cr_group_size == 0 {
        return layout_error(
            ctx,
            mapping_id,
            &format!("CR group size is 0 for mapping {mapping_id}."),
        );
    }

    // ── Get CR chain table ────────────────────────────────────────────────
    let cr_ct = match get_chain_table_chains(info, m.cr_chain_table_id, m.cr_chain_table_version) {
        Some(chains) => chains,
        None => {
            return layout_error(
                ctx,
                mapping_id,
                &format!(
                    "CR Chain Table <strong>{}</strong> v{} not found.",
                    m.cr_chain_table_id, m.cr_chain_table_version,
                ),
            );
        }
    };

    // ── Get EC chain table ────────────────────────────────────────────────
    let ec_ct: Vec<u32> =
        get_chain_table_chains(info, m.ec_chain_table_id, m.ec_chain_table_version)
            .unwrap_or_default();

    // ── Auto-detect dominant disk capacity ────────────────────────────────
    let detected_cap = detect_dominant_capacity(&cr_ct, info, space_info);
    let effective_capacity = expected_capacity.or(detected_cap.map(|(cap, _)| cap));
    // The form pre-fills the detected capacity rounded to 3 decimal TiB, so a
    // re-submitted prefilled value differs slightly from the detected bytes.
    // Treat values within 0.5% relative difference as auto-matched so the label
    // stays "(auto, N disks)" instead of flipping to "(manual)".
    let same_capacity = |a: u64, b: u64| -> bool {
        if a == b {
            return true;
        }
        let bf = b as f64;
        bf > 0.0 && ((a as f64 - bf).abs() / bf) <= 0.005
    };
    let capacity_source = match (expected_capacity, detected_cap) {
        (Some(ec), Some((dc, n))) if same_capacity(ec, dc) => {
            format!("{} (auto, {} disks)", components::format_bytes(dc), n)
        }
        (Some(ec), _) => format!("{} (manual)", components::format_bytes(ec)),
        (None, Some((dc, n))) => {
            format!("{} (auto, {} disks)", components::format_bytes(dc), n)
        }
        (None, None) => "N/A".to_string(),
    };

    // Determine CR/EC usage from mode, with fallback.
    let (use_cr, use_ec) = {
        let cr = mode != "ec_only";
        let ec = mode != "cr_only";
        if ec && ec_ct.is_empty() && !cr {
            (true, false)
        } else {
            (cr, ec)
        }
    };
    let effective_mode = match (use_cr, use_ec) {
        (true, false) => "cr_only",
        (false, true) => "ec_only",
        _ => "both",
    };

    let cr_total = cr_ct.len();
    let bucket_size_actual = bucket_size;

    if bucket_size_actual == 0 || cr_total % bucket_size_actual != 0 {
        return layout_error(
            ctx,
            mapping_id,
            &format!(
                r#"<p>CR chain count ({cr_total}) is not divisible by bucket_size ({bucket_size_actual}).</p>
<p>Valid bucket sizes: divisors of {cr_total}.</p>"#
            ),
        );
    }
    let bucket_count = cr_total / bucket_size_actual;

    // ── Build bucket rows ──────────────────────────────────────────────────
    let mut rows: Vec<BucketRow> = Vec::with_capacity(bucket_count);
    let mut focus_detail_disks: Vec<BucketDiskDetail> = Vec::new();
    // Save the chain ID lists for the focused bucket (to map targets→chains).
    let mut focus_cr_chain_ids: Vec<u32> = Vec::new();
    let mut focus_ec_chain_ids: Vec<u32> = Vec::new();
    // Reverse mapping for disk-centric view: disk_label -> (used_pct, Vec<(bucket_idx, cr, ec)>)
    let mut disk_bucket_map: DiskBucketMap = HashMap::new();

    for bi in 0..bucket_count {
        let cr_chain_start_idx = bi * bucket_size_actual; // 0-based index into cr_ct
        let cr_chain_end_idx = cr_chain_start_idx + bucket_size_actual;

        // CR chain IDs in this bucket
        let cr_chain_ids = &cr_ct[cr_chain_start_idx..cr_chain_end_idx];

        // Collect (node_id, target_id, is_ec, is_serving) tuples:
        let mut all_targets: Vec<(u32, u64, bool, bool)> = Vec::new();

        // 1) CR chain targets
        if use_cr {
            for (nid, tid, is_serving) in collect_targets_for_chains(cr_chain_ids, info) {
                all_targets.push((nid, tid, false, is_serving));
            }
        }

        // 2) EC chain targets for overlapping EC groups
        if use_ec && !ec_ct.is_empty() {
            let first_group = cr_chain_start_idx / cr_group_size;
            let last_group = (cr_chain_end_idx - 1) / cr_group_size;

            for g in first_group..=last_group {
                let ec_start = g * ec_group_size;
                let ec_end = (ec_start + ec_group_size).min(ec_ct.len());
                if ec_start < ec_ct.len() {
                    let ec_chain_ids = &ec_ct[ec_start..ec_end];
                    for (nid, tid, is_serving) in collect_targets_for_chains(ec_chain_ids, info) {
                        all_targets.push((nid, tid, true, is_serving));
                    }
                }
            }
        }

        // Save chain info for the focused bucket
        if focus_bucket == Some(bi) {
            focus_cr_chain_ids = cr_chain_ids.to_vec();
            // Collect EC chain IDs for this bucket
            if use_ec && !ec_ct.is_empty() {
                let first_group = cr_chain_start_idx / cr_group_size;
                let last_group = (cr_chain_end_idx - 1) / cr_group_size;
                for g in first_group..=last_group {
                    let ec_start = g * ec_group_size;
                    let ec_end = (ec_start + ec_group_size).min(ec_ct.len());
                    if ec_start < ec_ct.len() {
                        focus_ec_chain_ids.extend_from_slice(&ec_ct[ec_start..ec_end]);
                    }
                }
            }
        }

        // Deduplicate by (node_id, target_id). Merge is_ec and is_serving flags.
        let mut seen: HashMap<(u32, u64), (bool, bool)> = HashMap::new();
        all_targets.retain(|(nid, tid, is_ec, is_serving)| {
            if let Some(existing) = seen.get_mut(&(*nid, *tid)) {
                existing.0 |= *is_ec;
                existing.1 &= *is_serving; // non-serving wins (AND = any false → false)
                false
            } else {
                seen.insert((*nid, *tid), (*is_ec, *is_serving));
                true
            }
        });

        // Build set of unstable disk labels (disks with any non-SERVING target).
        let unstable_disks: std::collections::HashSet<String> = if exclude_non_serving {
            let mut set = std::collections::HashSet::new();
            for &(nid, tid, _, is_serving) in &all_targets {
                if !is_serving {
                    if let Some(si) = space_info.get(&nid) {
                        for disk in &si.disks {
                            if disk.target_ids.contains(&tid) {
                                set.insert(format!(
                                    "{}/{}",
                                    nid,
                                    disk.path.trim_start_matches('/')
                                ));
                                break;
                            }
                        }
                    }
                }
            }
            set
        } else {
            std::collections::HashSet::new()
        };

        // Calculate usage percentages, deduplicated by disk label.
        // (used_pct, label, has_cr, has_ec)
        let mut seen_labels: HashMap<String, (f64, String, bool, bool)> = HashMap::new();
        let is_focus = focus_bucket == Some(bi);

        for &(nid, tid, is_ec, _is_serving) in &all_targets {
            // Get full disk info
            if let Some(si) = space_info.get(&nid) {
                for disk in &si.disks {
                    if disk.target_ids.contains(&tid) {
                        // Capacity filter
                        if let Some(expected) = effective_capacity {
                            let lo = (expected as f64 * (1.0 - capacity_margin)) as u64;
                            let hi = (expected as f64 * (1.0 + capacity_margin)) as u64;
                            if disk.capacity < lo || disk.capacity > hi {
                                break;
                            }
                        }
                        if disk.capacity > 0 {
                            let label = format!("{}/{}", nid, disk.path.trim_start_matches('/'));
                            // Exclude unstable disks when requested
                            if exclude_non_serving && unstable_disks.contains(&label) {
                                break;
                            }
                            let used = disk.capacity.saturating_sub(disk.free);
                            let pct = used as f64 / disk.capacity as f64;
                            // Deduplicate by label: each disk appears once per bucket.
                            let entry = seen_labels.entry(label.clone()).or_insert((
                                pct,
                                label.clone(),
                                false,
                                false,
                            ));
                            entry.0 = pct;
                            entry.2 |= !is_ec; // CR flag
                            entry.3 |= is_ec; // EC flag
                                              // Track reverse mapping: disk -> buckets
                            let map_entry = disk_bucket_map
                                .entry(label.clone())
                                .or_insert_with(|| (pct, Vec::new()));
                            map_entry.0 = pct; // refresh used_pct
                                               // Check if we already have an entry for this bucket
                            let bucket_list = &mut map_entry.1;
                            if let Some(last) = bucket_list.last_mut() {
                                if last.0 == bi {
                                    last.1 |= !is_ec;
                                    last.2 |= is_ec;
                                } else {
                                    bucket_list.push((bi, !is_ec, is_ec));
                                }
                            } else {
                                bucket_list.push((bi, !is_ec, is_ec));
                            }
                            // Collect detail for focused bucket
                            if is_focus {
                                let mut tid_chain_ids: Vec<u32> = Vec::new();
                                for cid in &focus_cr_chain_ids {
                                    if let Some(chain) = info.chains.get(&cid.to_string()) {
                                        if chain.targets.iter().any(|ct| ct.target_id == tid) {
                                            tid_chain_ids.push(*cid);
                                        }
                                    }
                                }
                                for cid in &focus_ec_chain_ids {
                                    if let Some(chain) = info.chains.get(&cid.to_string()) {
                                        if chain.targets.iter().any(|ct| ct.target_id == tid) {
                                            tid_chain_ids.push(*cid);
                                        }
                                    }
                                }
                                // Merge into existing entry by label (one disk can
                                // host multiple targets/chains — show it once, with
                                // deduplicated chain IDs).
                                if let Some(existing) =
                                    focus_detail_disks.iter_mut().find(|d| d.label == label)
                                {
                                    for cid in &tid_chain_ids {
                                        if !existing.chain_ids.contains(cid) {
                                            existing.chain_ids.push(*cid);
                                        }
                                    }
                                } else {
                                    focus_detail_disks.push(BucketDiskDetail {
                                        label,
                                        used_pct: pct,
                                        capacity: disk.capacity,
                                        free: disk.free,
                                        chain_ids: tid_chain_ids,
                                    });
                                }
                            }
                        }
                        break;
                    }
                }
            }
        }

        let mut all_disk_entries: Vec<(f64, String, bool, bool)> =
            seen_labels.into_values().collect();
        if all_disk_entries.is_empty() {
            rows.push(BucketRow {
                idx: bi,
                chain_start: cr_chain_start_idx + 1, // 1-based
                chain_end: cr_chain_end_idx,         // 1-based, inclusive
                disk_count: 0,
                max_pct: 0.0,
                min_pct: 0.0,
                avg_pct: 0.0,
                max_disk_label: String::new(),
                min_disk_label: String::new(),
            });
            continue;
        }

        all_disk_entries.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
        let min_pct = all_disk_entries[0].0;
        let max_pct = all_disk_entries.last().unwrap().0;
        let avg_pct =
            all_disk_entries.iter().map(|e| e.0).sum::<f64>() / all_disk_entries.len() as f64;

        // Split entries by CR / EC origin for separate label display.
        let cr_entries: Vec<(f64, &str)> = all_disk_entries
            .iter()
            .filter(|e| e.2)
            .map(|e| (e.0, e.1.as_str()))
            .collect();
        let ec_entries: Vec<(f64, &str)> = all_disk_entries
            .iter()
            .filter(|e| e.3)
            .map(|e| (e.0, e.1.as_str()))
            .collect();

        let show_labels = (max_pct - min_pct) > 0.005;
        let (max_label, min_label) = if show_labels {
            let render_cell = |entries: &[(f64, &str)], heavy: bool| -> String {
                if entries.is_empty() {
                    return String::new();
                }
                let mut sorted = entries.to_vec();
                if heavy {
                    sorted
                        .sort_by(|a, b| b.0.partial_cmp(&a.0).unwrap_or(std::cmp::Ordering::Equal));
                } else {
                    sorted
                        .sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
                }
                let target = if heavy {
                    sorted[0].0
                } else {
                    sorted.last().unwrap().0
                };
                let mut picks: Vec<(f64, &str)> = Vec::new();
                for &(pct, label) in &sorted {
                    if (pct - target).abs() < 0.001 {
                        picks.push((pct, label));
                    }
                }
                picks.sort_by(|a, b| a.1.cmp(b.1));
                render_label_popup(&picks, ctx.cluster_prefix)
            };
            let parts = |heavy: bool| -> String {
                let mut lines = Vec::new();
                let cr = render_cell(&cr_entries, heavy);
                let ec = render_cell(&ec_entries, heavy);
                if !cr.is_empty() {
                    lines.push(format!(
                        r#"<div class="ec-disk-line"><span class="ec-disk-kind">CR</span>{cr}</div>"#
                    ));
                }
                if !ec.is_empty() {
                    lines.push(format!(
                        r#"<div class="ec-disk-line"><span class="ec-disk-kind">EC</span>{ec}</div>"#
                    ));
                }
                if lines.is_empty() {
                    String::new()
                } else {
                    format!(r#"<div class="ec-disk-cell">{}</div>"#, lines.join(""))
                }
            };
            (parts(true), parts(false))
        } else {
            (
                r#"<div class="ec-disk-cell"><span class="muted">—</span></div>"#.to_string(),
                r#"<div class="ec-disk-cell"><span class="muted">—</span></div>"#.to_string(),
            )
        };

        rows.push(BucketRow {
            idx: bi,
            chain_start: cr_chain_start_idx + 1,
            chain_end: cr_chain_end_idx,
            disk_count: all_disk_entries.len(),
            max_pct,
            min_pct,
            avg_pct,
            max_disk_label: max_label,
            min_disk_label: min_label,
        });
    }

    // ── Build map summary card ────────────────────────────────────────────
    let mode_display = match effective_mode {
        "cr_only" => "CR Only",
        "ec_only" => "EC Only",
        _ => "CR + EC",
    };
    let filter_info = {
        let mut parts = Vec::new();
        if exclude_non_serving {
            parts.push("exclude non-SERVING".to_string());
        }
        if let Some(ec) = effective_capacity {
            parts.push(format!(
                "capacity ~{} ±{:.0}% ({})",
                components::format_bytes(ec),
                capacity_margin * 100.0,
                capacity_source,
            ));
        }
        if parts.is_empty() {
            "none".to_string()
        } else {
            parts.join(", ")
        }
    };
    let info_html = format!(
        r#"<div class="detail-card" style="margin-bottom:16px">
  <h3>EC Mapping {mapping_id}</h3>
  <div class="detail-row"><div class="label">CR Chain Table</div><div class="value">{cr_ct_id} (v{cr_ct_ver}) — {cr_total} chains</div></div>
  <div class="detail-row"><div class="label">EC Chain Table</div><div class="value">{ec_ct_id} (v{ec_ct_ver}) — {ec_ct_len} chains</div></div>
  <div class="detail-row"><div class="label">CR Group Size</div><div class="value">{cr_group_size} / EC Group = {k}+{m_parity}</div></div>
  <div class="detail-row"><div class="label">Bucket Size</div><div class="value">{bucket_size_actual} → {bucket_count} buckets</div></div>
  <div class="detail-row"><div class="label">Mode</div><div class="value">{mode_display}</div></div>
  <div class="detail-row"><div class="label">Filters</div><div class="value">{filter_info}</div></div>
</div>"#,
        cr_ct_id = m.cr_chain_table_id,
        cr_ct_ver = m.cr_chain_table_version,
        cr_total = cr_total,
        ec_ct_id = m.ec_chain_table_id,
        ec_ct_ver = m.ec_chain_table_version,
        ec_ct_len = ec_ct.len(),
        cr_group_size = cr_group_size,
        k = k,
        m_parity = m_parity,
        bucket_size_actual = bucket_size_actual,
        bucket_count = bucket_count,
    );

    // ── Build CT table rows JSON ──────────────────────────────────────────
    let mut rows_json = String::from("[");
    for (i, r) in rows.iter().enumerate() {
        if i > 0 {
            rows_json.push(',');
        }
        let max_disk_esc = js_str(&r.max_disk_label);
        let min_disk_esc = js_str(&r.min_disk_label);
        let focus_url = format!("{}/ec-mappings/{}/space", ctx.cluster_prefix, mapping_id);
        // Build query string preserving current params + focus_bucket
        let focus_qs = build_focus_qs(
            bucket_size_actual,
            mode,
            exclude_non_serving,
            expected_capacity,
            capacity_margin,
            Some(r.idx),
            view,
        );
        let focus_link = js_str(&format!(
            r#"<a href="{focus_url}?{focus_qs}" class="id-link">{}</a>"#,
            format_args!("bucket {}", r.idx),
        ));
        rows_json.push_str(&format!(
            r#"{{"focus_link":"{focus_link}","chain_range":"{}-{}","disk_count":{},"max_pct":{:.4},"min_pct":{:.4},"avg_pct":{:.4},"max_diff_pct":{:.4},"max_disk":"{max_disk_esc}","min_disk":"{min_disk_esc}"}}"#,
            r.chain_start,
            r.chain_end,
            r.disk_count,
            r.max_pct * 100.0,
            r.min_pct * 100.0,
            r.avg_pct * 100.0,
            (r.max_pct - r.min_pct) * 100.0,
        ));
    }
    rows_json.push(']');

    let columns_json = concat!(
        r#"["#,
        r#"{"key":"focus_link","label":"Bucket","type":"html"},"#,
        r#"{"key":"chain_range","label":"CR Chains","type":"text","style":"font-family:monospace;font-size:11px"},"#,
        r#"{"key":"disk_count","label":"Disks","type":"id"},"#,
        r#"{"key":"max_pct","label":"Max Used %","type":"bar"},"#,
        r#"{"key":"min_pct","label":"Min Used %","type":"bar"},"#,
        r#"{"key":"avg_pct","label":"Avg Used %","type":"bar"},"#,
        r#"{"key":"max_diff_pct","label":"Max−Min Δ%","type":"bar"},"#,
        r#"{"key":"max_disk","label":"Heaviest Disk","type":"html","style":"font-size:11px"},"#,
        r#"{"key":"min_disk","label":"Lightest Disk","type":"html","style":"font-size:11px"}"#,
        r#"]"#,
    );

    let cluster_prefix_js = js_str(ctx.cluster_prefix);

    // ── Bucket size + filters form ────────────────────────────────────────
    let current_path = format!("{}/ec-mappings/{}/space", ctx.cluster_prefix, mapping_id);
    let cr_sel = if mode == "cr_only" { " selected" } else { "" };
    let ec_sel = if mode == "ec_only" { " selected" } else { "" };
    let both_sel = if mode == "both" || mode.is_empty() {
        " selected"
    } else {
        ""
    };
    let excl_checked = if exclude_non_serving { " checked" } else { "" };
    // Pre-fill with detected capacity when user hasn't specified one.
    let ec_cap_val = expected_capacity
        .or_else(|| detected_cap.map(|(cap, _)| cap))
        .map(|v| {
            let tb = v as f64 / (1024u64.pow(4) as f64);
            format!("{:.3} TiB", tb)
        })
        .unwrap_or_default();
    let cap_margin_pct = (capacity_margin * 100.0) as u32;
    let buckets_sel = if view == "buckets" || view.is_empty() {
        " selected"
    } else {
        ""
    };
    let disks_sel = if view == "disks" { " selected" } else { "" };
    let selector = format!(
        r#"<div class="detail-card" style="margin-bottom:16px">
  <form method="GET" action="{current_path}" style="display:flex;align-items:center;gap:12px;flex-wrap:wrap">
    <label for="ec-bucket-size" style="font-size:12px;font-weight:600;color:#64748b;white-space:nowrap">Bucket Size:</label>
    <input type="number" id="ec-bucket-size" name="bucket_size" value="{bucket_size_actual}" min="1" max="{cr_total}"
           style="width:80px;padding:6px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
    <label for="ec-mode" style="font-size:12px;font-weight:600;color:#64748b;white-space:nowrap;margin-left:8px">Mode:</label>
    <select id="ec-mode" name="mode" style="padding:6px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
      <option value="both"{both_sel}>CR + EC</option>
      <option value="cr_only"{cr_sel}>CR Only</option>
      <option value="ec_only"{ec_sel}>EC Only</option>
    </select>
    <label for="ec-exclude" style="font-size:12px;font-weight:600;color:#64748b;white-space:nowrap;margin-left:8px">
      <input type="hidden" name="exclude_non_serving" value="0">
      <input type="checkbox" id="ec-exclude" name="exclude_non_serving" value="1"{excl_checked} style="vertical-align:middle">
      Exclude non-SERVING
    </label>
    <label for="ec-expected-capacity" style="font-size:12px;font-weight:600;color:#64748b;white-space:nowrap;margin-left:8px">Exp. Capacity:</label>
    <input type="text" id="ec-expected-capacity" name="expected_capacity" value="{ec_cap_val}"
           placeholder="e.g. 16TB"
           style="width:100px;padding:6px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px"
           title="Filter disks whose capacity is within ±margin of this value (e.g. 16TB, 8TB)">
    <label for="ec-capacity-margin" style="font-size:12px;font-weight:600;color:#64748b">±</label>
    <input type="number" id="ec-capacity-margin" name="capacity_margin" value="{cap_margin_pct}" min="0" max="50" step="1"
           style="width:60px;padding:6px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px"
           title="Capacity margin in percent (default 5%)" aria-label="Capacity margin percent">
    <span style="font-size:12px;color:#64748b">%</span>
    <label for="ec-view" style="font-size:12px;font-weight:600;color:#64748b;white-space:nowrap;margin-left:8px">View:</label>
    <select id="ec-view" name="view" style="padding:6px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
      <option value="buckets"{buckets_sel}>Buckets</option>
      <option value="disks"{disks_sel}>Disks</option>
    </select>
    <button type="submit" class="btn" style="font-size:12px;padding:4px 12px">Apply</button>
    <!-- clear focus_bucket when changing settings -->
    <input type="hidden" name="focus_bucket" value="">
  </form>
</div>"#,
    );

    // ── Disk-centric view table (when view == "disks") ───────────────────
    let disk_view_html = if view == "disks" {
        render_disk_view(&disk_bucket_map)
    } else {
        String::new()
    };

    // ── Focus detail section ──────────────────────────────────────────────
    let focus_detail_html = if let Some(fb) = focus_bucket {
        render_focus_detail(
            fb,
            &rows,
            &focus_detail_disks,
            bucket_size_actual,
            ctx.cluster_prefix,
        )
    } else {
        String::new()
    };

    // Back link: if focused, link back to unfocused view
    let back_nav = if focus_bucket.is_some() {
        let unfocus_qs = build_focus_qs(
            bucket_size_actual,
            mode,
            exclude_non_serving,
            expected_capacity,
            capacity_margin,
            None,
            view,
        );
        format!(
            r#"<a href="{cluster_prefix}/ec-mappings/{mapping_id}/space?{unfocus_qs}" class="id-link">&larr; Back to All Buckets</a>"#,
            cluster_prefix = ctx.cluster_prefix,
        )
    } else {
        format!(
            r#"<a href="{cluster_prefix}/ec-mappings/{mapping_id}" class="id-link">&larr; Back to EC Mapping</a>"#,
            cluster_prefix = ctx.cluster_prefix,
        )
    };

    let show_bucket_view = view != "disks";
    let bucket_table_html = if show_bucket_view {
        format!(
            r#"<script>window.__CT_TABLE__={{"columns":{columns_json},"rows":{rows_json},"cluster_prefix":"{cluster_prefix_js}","defaultSort":"max_diff_pct","defaultSortDir":"desc"}};</script>
<div id="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>"#,
        )
    } else {
        String::new()
    };

    let content = format!(
        r#"<div class="header">
  <h1>EC Mapping {mapping_id} &mdash; Bucket Space <span style="font-size:14px;font-weight:400;color:#64748b">({mode_display})</span></h1>
  <div class="meta">{back_nav}</div>
</div>
{info_html}
{selector}
{bucket_table_html}
{disk_view_html}
{focus_detail_html}"#,
        back_nav = back_nav,
    );

    components::layout(ctx, &content)
}

/// Get the ordered chain ID list from a chain table by id and version.
fn get_chain_table_chains(info: &RoutingInfo, table_id: u32, version: u32) -> Option<Vec<u32>> {
    let versions = info.chain_tables.get(&table_id.to_string())?;
    let ct = versions
        .get(&version.to_string())
        .or_else(|| components::get_latest_chain_table(versions))?;
    Some(ct.chains.clone())
}
