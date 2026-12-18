use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};
use crate::state::StorageNodeSpaceInfo;

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

/// Sort order for target public states: `LASTSRV` (a special OFFLINE state
/// that still holds the last copy) first, then hard failures, then transient
/// states, then healthy SERVING last.
fn target_state_order(state: &hf3fs_client::PublicTargetState) -> u8 {
    use hf3fs_client::PublicTargetState::*;
    match state {
        Lastsrv => 0,
        Offline | Invalid => 1,
        Syncing | Waiting => 2,
        Serving => 3,
    }
}

pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    params: &HashMap<String, String>,
) -> String {
    // ── Filters from URL params ───────────────────────────────────────────
    // ?ct_id=<chain_table_id>  — filter to targets in that chain table
    // ?node_id=<node_id>       — filter by node_id
    // ?disk_index=<idx>        — filter by disk_index
    // ?fe_status=<state>       — filter by public state (e.g. OFFLINE / SYNCING)
    let selected_ct_id: Option<u32> = params.get("ct_id").and_then(|s| s.parse().ok());
    let filter_node_id: Option<u32> = params.get("node_id").and_then(|s| s.parse().ok());
    let filter_disk_index: Option<u32> = params.get("disk_index").and_then(|s| s.parse().ok());
    let filter_fe_status = params.get("fe_status").map(|s| s.as_str());

    // Build allowed target IDs for chain table filter.
    let ct_target_filter: Option<std::collections::HashSet<u64>> =
        selected_ct_id.and_then(|ct_id| {
            let versions_map = info.chain_tables.get(&ct_id.to_string())?;
            let ct = components::get_latest_chain_table(versions_map)?;
            let target_ids: std::collections::HashSet<u64> = ct
                .chains
                .iter()
                .filter_map(|chain_id| info.chains.get(&chain_id.to_string()))
                .flat_map(|chain| chain.targets.iter().map(|t| t.target_id))
                .collect();
            Some(target_ids)
        });

    // Build CR/EC type maps by chain_id -> type.
    let mut cr_chains: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut ec_chains: std::collections::HashSet<u32> = std::collections::HashSet::new();
    for m in info.cr_ec_mappings.values() {
        if let Some(versions) = info.chain_tables.get(&m.cr_chain_table_id.to_string()) {
            if let Some(ct) = components::get_latest_chain_table(versions) {
                for chain_id in &ct.chains {
                    cr_chains.insert(*chain_id);
                }
            }
        }
        if let Some(versions) = info.chain_tables.get(&m.ec_chain_table_id.to_string()) {
            if let Some(ct) = components::get_latest_chain_table(versions) {
                for chain_id in &ct.chains {
                    ec_chains.insert(*chain_id);
                }
            }
        }
    }

    // Collect all targets to build selector options and the final list.
    let all_targets: Vec<(u64, &hf3fs_client::TargetInfo)> = info
        .targets
        .iter()
        .map(|(k, v)| (k.parse::<u64>().unwrap_or(0), v))
        .collect();

    // Build unique sorted node_id list (from all targets, regardless of other filters).
    let mut all_node_ids: Vec<u32> = all_targets
        .iter()
        .filter_map(|(_, t)| t.node_id)
        .collect::<std::collections::HashSet<_>>()
        .into_iter()
        .collect();
    all_node_ids.sort();

    // Build unique sorted disk_index list (scoped to selected node_id if any, else all).
    let mut all_disk_indexes: Vec<u32> = all_targets
        .iter()
        .filter(|(_, t)| {
            if let Some(nid) = filter_node_id {
                t.node_id == Some(nid)
            } else {
                true
            }
        })
        .filter_map(|(_, t)| t.disk_index)
        .collect::<std::collections::HashSet<_>>()
        .into_iter()
        .collect();
    all_disk_indexes.sort();

    // Collect targets with all filters applied.
    let mut targets: Vec<(u64, &hf3fs_client::TargetInfo)> = all_targets
        .into_iter()
        .filter(|(id, t)| {
            if let Some(ref allowed) = ct_target_filter {
                if !allowed.contains(id) {
                    return false;
                }
            }
            if let Some(nid) = filter_node_id {
                if t.node_id != Some(nid) {
                    return false;
                }
            }
            if let Some(di) = filter_disk_index {
                if t.disk_index != Some(di) {
                    return false;
                }
            }
            if let Some(s) = filter_fe_status {
                if components::public_state_str(&t.public_state) != s {
                    return false;
                }
            }
            true
        })
        .collect();
    // Default order: abnormal target states first, then SERVING targets whose
    // chain is CRITICAL/UNSERVICEABLE, then other targets; ties by target_id.
    targets.sort_by_key(|(id, t)| {
        let state_order = target_state_order(&t.public_state);
        let chain_urgent = info
            .chains
            .get(&t.chain_id.to_string())
            .is_some_and(|chain| matches!(health.status(chain), "CRITICAL" | "UNSERVICEABLE"));
        let order = if state_order < 3 {
            state_order
        } else if chain_urgent {
            3
        } else {
            4
        };
        (order, *id)
    });

    let mut rows_json = String::from("[");
    for (i, (target_id, target)) in targets.iter().enumerate() {
        let pub_str = components::public_state_str(&target.public_state);
        let loc_str = components::local_state_str(&target.local_state);
        let chain_id = target.chain_id;
        let disk_index_str = match target.disk_index {
            Some(d) => d.to_string(),
            None => "null".to_string(),
        };
        let used = target.used_size;
        let disabled = target.disabled;
        let node_id_val = target.node_id.map_or(0u32, |n| n);
        let media_type = match (target.node_id, target.disk_index) {
            (Some(node_id), Some(disk_index)) => components::disk_media_str(
                crate::state::disk_media_at(space_info, node_id, disk_index),
            ),
            _ => components::disk_media_str(hf3fs_client::DiskMediaType::Unknown),
        };
        // Recovery progress of a SYNCING target; also rendered inside the
        // Public State capsule (see table.js `badgeHtml`).
        let public_state_progress = health
            .target_sync_progress(*target_id)
            .map(|pct| format!("{pct:.1}"))
            .unwrap_or_else(|| "null".to_string());

        let chain_type = if cr_chains.contains(&chain_id) && ec_chains.contains(&chain_id) {
            "CR+EC"
        } else if cr_chains.contains(&chain_id) {
            "CR"
        } else if ec_chains.contains(&chain_id) {
            "EC"
        } else {
            "-"
        };
        // Derived status of the enclosing chain; `-` when the chain is absent
        // from the routing snapshot.
        let chain_status = info
            .chains
            .get(&chain_id.to_string())
            .map(|chain| health.status(chain))
            .unwrap_or("-");

        if i > 0 {
            rows_json.push(',');
        }
        rows_json.push_str(&format!(
            concat!(
                r#"{{"#,
                r#""target_id":{target_id},"#,
                r#""chain_id":{chain_id},"#,
                r#""node_id":{node_id},"#,
                r#""disk_index":{disk_index},"#,
                r#""media_type":"{media_type}","#,
                r#""public_state":"{pub_str}","#,
                r#""public_state_progress":{public_state_progress},"#,
                r#""local_state":"{loc_str}","#,
                r#""used_size":{used},"#,
                r#""chain_type":"{chain_type}","#,
                r#""chain_status":"{chain_status}","#,
                r#""disabled":{disabled}"#,
                r#"}}"#
            ),
            target_id = target_id,
            chain_id = chain_id,
            node_id = node_id_val,
            disk_index = disk_index_str,
            media_type = media_type,
            pub_str = pub_str,
            public_state_progress = public_state_progress,
            loc_str = loc_str,
            used = used,
            chain_type = chain_type,
            chain_status = chain_status,
            disabled = disabled,
        ));
    }
    rows_json.push(']');

    let columns_json = concat!(
        r#"["#,
        r#"{"key":"target_id","label":"Target ID","type":"link","entity":"targets"},"#,
        r#"{"key":"chain_id","label":"Chain ID","type":"link","entity":"chains"},"#,
        r#"{"key":"node_id","label":"Node ID","type":"link","entity":"nodes"},"#,
        r#"{"key":"disk_index","label":"Disk Index","type":"disklink","media_key":"media_type"},"#,
        r#"{"key":"public_state","label":"Public State","type":"enum","values":["SERVING","LASTSRV","SYNCING","WAITING","OFFLINE","INVALID"],"progress_key":"public_state_progress"},"#,
        r#"{"key":"local_state","label":"Local State","type":"enum","values":["UPTODATE","ONLINE","OFFLINE","INVALID"]},"#,
        r#"{"key":"used_size","label":"Used Size","type":"bytes"},"#,
        r#"{"key":"chain_type","label":"Type","type":"enum","values":["CR","EC","CR+EC","-"]},"#,
        r#"{"key":"chain_status","label":"Chain Status","type":"enum","values":["UNAVAILABLE","UNSERVICEABLE","CRITICAL","SYNCING","PARTIAL","SERVING","-"]},"#,
        r#"{"key":"disabled","label":"Disabled","type":"bool"}"#,
        r#"]"#
    );

    let cluster_prefix_js = js_str(ctx.cluster_prefix);
    let targets_base_url = format!("{}/targets", ctx.cluster_prefix);
    let filter_bar = build_targets_filter_bar(
        info,
        selected_ct_id,
        filter_node_id,
        filter_disk_index,
        &all_node_ids,
        &all_disk_indexes,
        &targets_base_url,
    );

    let content = format!(
        r#"{filter_bar}<script>window.__CT_TABLE__={{"columns":{columns_json},"rows":{rows_json},"cluster_prefix":"{cluster_prefix_js}"}};</script>
<div id="ct-root">
<table>
<thead><tr></tr></thead>
<tbody></tbody>
</table>
<div class="ct-footer"></div>
</div>"#,
    );

    components::layout(ctx, &content)
}

/// Build filter bar HTML for the targets page.
/// All three selectors navigate immediately on change (no Apply button needed).
fn build_targets_filter_bar(
    info: &RoutingInfo,
    selected_ct_id: Option<u32>,
    filter_node_id: Option<u32>,
    filter_disk_index: Option<u32>,
    all_node_ids: &[u32],
    all_disk_indexes: &[u32],
    base_url: &str,
) -> String {
    let escaped_base = components::html_escape(base_url);

    // Chain table options
    let mut ct_ids: Vec<u32> = info
        .chain_tables
        .keys()
        .filter_map(|k| k.parse::<u32>().ok())
        .collect();
    ct_ids.sort();

    let mut ct_options = String::from(r#"<option value="">All Chain Tables</option>"#);
    for ct_id in &ct_ids {
        let selected = if selected_ct_id == Some(*ct_id) {
            " selected"
        } else {
            ""
        };
        ct_options.push_str(&format!(
            r#"<option value="{ct_id}"{selected}>Chain Table {ct_id}</option>"#,
        ));
    }

    // Node ID options
    let mut node_options = String::from(r#"<option value="">All Nodes</option>"#);
    for nid in all_node_ids {
        let selected = if filter_node_id == Some(*nid) {
            " selected"
        } else {
            ""
        };
        node_options.push_str(&format!(
            r#"<option value="{nid}"{selected}>{nid}</option>"#,
        ));
    }

    // Disk index options
    let mut disk_options = String::from(r#"<option value="">All Disks</option>"#);
    for di in all_disk_indexes {
        let selected = if filter_disk_index == Some(*di) {
            " selected"
        } else {
            ""
        };
        disk_options.push_str(&format!(r#"<option value="{di}"{selected}>{di}</option>"#,));
    }

    // Render the filter bar with searchable dropdowns.
    // Each select navigates immediately on change. No Apply/Clear button.
    format!(
        r#"<div class="page-filters">
  <div class="filter-field">
    <label class="filter-label" for="pf-ct-id">Chain Table</label>
    <div class="pf-wrap" id="pf-ct-id-wrap">
      <select id="pf-ct-id" class="filter-select" onchange="navigateTargetsFilter('{escaped_base}')">
        {ct_options}
      </select>
    </div>
  </div>
  <div class="filter-field">
    <label class="filter-label" for="pf-node-id">Node ID</label>
    <div class="pf-wrap" id="pf-node-id-wrap">
      <select id="pf-node-id" class="filter-select" onchange="navigateTargetsFilter('{escaped_base}')">
        {node_options}
      </select>
    </div>
  </div>
  <div class="filter-field">
    <label class="filter-label" for="pf-disk-index">Disk Index</label>
    <div class="pf-wrap" id="pf-disk-index-wrap">
      <select id="pf-disk-index" class="filter-select" onchange="navigateTargetsFilter('{escaped_base}')">
        {disk_options}
      </select>
    </div>
  </div>
</div>
<script>
function navigateTargetsFilter(base) {{
  var ct = document.getElementById('pf-ct-id').value;
  var nid = document.getElementById('pf-node-id').value;
  var di = document.getElementById('pf-disk-index').value;
  var qs = new URLSearchParams(window.location.search);
  ['ct_id', 'node_id', 'disk_index'].forEach(function(k) {{ qs.delete(k); }});
  if (ct) qs.set('ct_id', ct);
  if (nid) qs.set('node_id', nid);
  if (di) qs.set('disk_index', di);
  var query = qs.toString();
  window.location.href = base + (query ? '?' + query : '');
}}
(function() {{
  // Enhance <select> inside .pf-wrap with an accessible searchable combobox.
  document.querySelectorAll('.pf-wrap').forEach(function(wrap) {{
    var sel = wrap.querySelector('select');
    if (!sel) return;
    var label = document.querySelector('label[for="' + sel.id + '"]');
    var labelText = label ? label.textContent.trim() : '';
    // Collect all options.
    var opts = Array.from(sel.options);
    // Build a custom searchable dropdown.
    var container = document.createElement('div');
    container.className = 'pf-custom-select';
    // Display box (combobox trigger).
    var display = document.createElement('div');
    display.className = 'pf-display';
    display.tabIndex = 0;
    display.setAttribute('role', 'combobox');
    display.setAttribute('aria-haspopup', 'listbox');
    display.setAttribute('aria-expanded', 'false');
    if (labelText) display.setAttribute('aria-label', labelText);
    display.textContent = sel.options[sel.selectedIndex] ? sel.options[sel.selectedIndex].text : '';
    container.appendChild(display);
    // Dropdown panel.
    var panel = document.createElement('div');
    panel.className = 'pf-panel';
    // Search input.
    var search = document.createElement('input');
    search.type = 'text';
    search.className = 'pf-search';
    search.placeholder = 'Search\u2026';
    search.setAttribute('aria-label', 'Search ' + (labelText || 'options'));
    panel.appendChild(search);
    // Options list.
    var list = document.createElement('div');
    list.className = 'pf-options';
    list.setAttribute('role', 'listbox');
    function closePanel(focusDisplay) {{
      panel.classList.remove('pf-open');
      display.setAttribute('aria-expanded', 'false');
      if (focusDisplay) display.focus();
    }}
    function choose(opt) {{
      sel.value = opt.value;
      display.textContent = opt.text;
      closePanel(true);
      sel.dispatchEvent(new Event('change'));
    }}
    function renderOpts(q) {{
      list.innerHTML = '';
      opts.forEach(function(opt) {{
        if (q && opt.text.toLowerCase().indexOf(q.toLowerCase()) === -1) return;
        var item = document.createElement('div');
        item.className = 'pf-option' + (opt.value === sel.value ? ' pf-selected' : '');
        item.textContent = opt.text;
        item.tabIndex = 0;
        item.setAttribute('role', 'option');
        item.setAttribute('aria-selected', opt.value === sel.value ? 'true' : 'false');
        item.addEventListener('mousedown', function(e) {{
          e.preventDefault();
          choose(opt);
        }});
        item.addEventListener('keydown', function(e) {{
          if (e.key === 'Enter' || e.key === ' ' || e.key === 'Spacebar') {{
            e.preventDefault();
            choose(opt);
          }}
        }});
        list.appendChild(item);
      }});
    }}
    function openPanel() {{
      document.querySelectorAll('.pf-panel.pf-open').forEach(function(p) {{
        p.classList.remove('pf-open');
        var d = p.parentNode && p.parentNode.querySelector('.pf-display');
        if (d) d.setAttribute('aria-expanded', 'false');
      }});
      panel.classList.add('pf-open');
      display.setAttribute('aria-expanded', 'true');
      search.value = '';
      renderOpts('');
      search.focus();
    }}
    renderOpts('');
    panel.appendChild(list);
    container.appendChild(panel);
    // Toggle on display click / keyboard.
    display.addEventListener('click', function(e) {{
      e.stopPropagation();
      if (panel.classList.contains('pf-open')) closePanel(false); else openPanel();
    }});
    display.addEventListener('keydown', function(e) {{
      if (e.key === 'Enter' || e.key === ' ' || e.key === 'Spacebar' || e.key === 'ArrowDown') {{
        e.preventDefault();
        openPanel();
      }} else if (e.key === 'Escape') {{
        e.preventDefault();
        closePanel(false);
      }}
    }});
    panel.addEventListener('keydown', function(e) {{
      if (e.key === 'Escape') {{
        e.preventDefault();
        closePanel(true);
      }} else if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {{
        var items = Array.from(list.querySelectorAll('.pf-option'));
        if (!items.length) return;
        e.preventDefault();
        var idx = items.indexOf(document.activeElement);
        var next;
        if (e.key === 'ArrowDown') next = idx < 0 ? 0 : Math.min(idx + 1, items.length - 1);
        else next = idx <= 0 ? items.length - 1 : idx - 1;
        items[next].focus();
      }}
    }});
    search.addEventListener('input', function() {{ renderOpts(this.value); }});
    document.addEventListener('click', function() {{ closePanel(false); }});
    panel.addEventListener('click', function(e) {{ e.stopPropagation(); }});
    // Insert custom widget before the original select, hide it.
    wrap.insertBefore(container, sel);
    sel.style.display = 'none';
  }});
}})();
</script>"#,
    )
}

pub fn detail_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    id: &str,
) -> String {
    let target_id: u64 = id.parse().unwrap_or(0);

    let target = match info.targets.get(id) {
        Some(t) => t,
        None => return components::not_found_page(ctx, "Target", id),
    };

    let pub_str = components::public_state_str(&target.public_state);
    let loc_str = components::local_state_str(&target.local_state);
    let node_cell = match target.node_id {
        Some(nid) => components::node_link(ctx.cluster_prefix, nid),
        None => "-".to_string(),
    };

    let chain_id = target.chain_id;
    let disk_index = match (target.node_id, target.disk_index) {
        (Some(node_id), Some(disk_index)) => components::disk_index_target_link(
            ctx.cluster_prefix,
            Some(node_id),
            Some(disk_index),
            crate::state::disk_media_at(space_info, node_id, disk_index),
        ),
        _ => target.disk_index.map_or("-".to_string(), |d| d.to_string()),
    };
    let badge_pub =
        components::status_badge_with_progress(pub_str, health.target_sync_progress(target_id));
    let badge_loc = components::status_badge(loc_str);
    let used = components::format_bytes(target.used_size);
    let disabled = if target.disabled {
        r#"<span class="badge yellow">Yes</span>"#.to_string()
    } else {
        r#"<span class="badge green">No</span>"#.to_string()
    };
    let (disabled_ts, disabled_persist_ts) = if target.disabled {
        (
            components::format_timestamp_or(&target.disabled_timestamp, "—"),
            components::format_timestamp_or(&target.disabled_persist_timestamp, "—"),
        )
    } else {
        ("—".to_string(), "—".to_string())
    };

    let info_card = format!(
        r#"<div class="detail-card">
  <h3>Target Info</h3>
  <div class="detail-row"><div class="label">Target ID</div><div class="value">{target_id}</div></div>
  <div class="detail-row"><div class="label">Chain ID</div><div class="value">{}</div></div>
  <div class="detail-row"><div class="label">Node ID</div><div class="value">{node_cell}</div></div>
  <div class="detail-row"><div class="label">Disk Index</div><div class="value">{disk_index}</div></div>
  <div class="detail-row"><div class="label">Public State</div><div class="value">{badge_pub}</div></div>
  <div class="detail-row"><div class="label">Local State</div><div class="value">{badge_loc}</div></div>
  <div class="detail-row"><div class="label">Used Size</div><div class="value">{used}</div></div>
  <div class="detail-row"><div class="label">Disabled</div><div class="value">{disabled}</div></div>
  <div class="detail-row"><div class="label">Disabled At</div><div class="value">{disabled_ts}</div></div>
  <div class="detail-row"><div class="label">Disabled Persist Until</div><div class="value">{disabled_persist_ts}</div></div>
</div>"#,
        components::chain_link(ctx.cluster_prefix, chain_id),
    );

    let chain_id_str = target.chain_id.to_string();
    let chain_card = if let Some(chain) = info.chains.get(&chain_id_str) {
        let viz = components::chain_viz(&chain.targets, Some(target_id));
        let chain_status = health.status(chain);
        let targets_table = components::render_chain_targets_table(
            chain,
            info,
            health,
            space_info,
            Some(target_id),
            ctx.cluster_prefix,
            chain_status,
        );
        let cv = chain.chain_version;
        let status_badge = components::status_badge(chain_status);
        format!(
            r#"<div class="detail-card">
  <h3>Chain {chain_id} (v{cv})</h3>
  <div class="detail-row"><div class="label">Status</div><div class="value">{status_badge}</div></div>
  <div class="chain-viz">{viz}</div>
  {targets_table}
</div>"#,
        )
    } else {
        format!(
            r#"<div class="detail-card">
  <h3>Chain {chain_id}</h3>
  <p style="color:#94a3b8;font-size:13px">Chain not found in routing info.</p>
</div>"#,
        )
    };

    let back_url = format!("{}/targets", ctx.cluster_prefix);
    let content = format!(
        r#"<div class="header">
  <h1>Target {target_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to Targets</a></div>
</div>
<div class="detail-grid">
  {info_card}
  {chain_card}
</div>"#,
    );

    components::layout(ctx, &content)
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{
        ChainInfo, ChainTargetInfo, LocalTargetState, PublicTargetState, TargetInfo,
    };
    use std::collections::HashMap;

    /// Chain 100 has two targets but only one SERVING target -> CRITICAL.
    fn sample_info() -> RoutingInfo {
        let chains = HashMap::from([
            (
                "100".to_string(),
                ChainInfo {
                    chain_id: 100,
                    chain_version: 1,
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
            ),
            (
                "101".to_string(),
                ChainInfo {
                    chain_id: 101,
                    chain_version: 1,
                    targets: vec![ChainTargetInfo {
                        target_id: 1011,
                        public_state: PublicTargetState::Serving,
                    }],
                    ..Default::default()
                },
            ),
            // Single LASTSRV target: the last surviving copy, ranked first.
            (
                "102".to_string(),
                ChainInfo {
                    chain_id: 102,
                    chain_version: 1,
                    targets: vec![ChainTargetInfo {
                        target_id: 1021,
                        public_state: PublicTargetState::Lastsrv,
                    }],
                    ..Default::default()
                },
            ),
        ]);
        let target = |id: u64, chain_id: u32, state: PublicTargetState| {
            (
                id.to_string(),
                TargetInfo {
                    target_id: id,
                    chain_id,
                    public_state: state,
                    local_state: LocalTargetState::Uptodate,
                    node_id: Some(1),
                    disk_index: Some(0),
                    ..Default::default()
                },
            )
        };
        let targets = HashMap::from([
            target(1001, 100, PublicTargetState::Serving),
            target(1002, 100, PublicTargetState::Offline),
            target(1011, 101, PublicTargetState::Serving),
            target(1021, 102, PublicTargetState::Lastsrv),
        ]);
        RoutingInfo {
            chains,
            targets,
            ..Default::default()
        }
    }

    fn layout_context() -> LayoutContext<'static> {
        LayoutContext {
            title: "Targets",
            active_page: "targets",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/targets",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        }
    }

    #[test]
    fn list_page_exposes_the_enclosing_chain_status_per_target() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &HashMap::new(),
            &HashMap::new(),
        );
        assert!(html.contains(r#""key":"chain_status","label":"Chain Status""#));
        assert!(html.contains(r#""chain_status":"CRITICAL""#));
        assert!(html.contains(r#""chain_status":"SERVING""#));
    }

    #[test]
    fn list_page_sorts_critical_chain_targets_between_abnormal_and_healthy() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &HashMap::new(),
            &HashMap::new(),
        );
        let rows = html
            .split_once("window.__CT_TABLE__=")
            .expect("table config")
            .1
            .split_once(";</script>")
            .expect("table config end")
            .0;
        let table: serde_json::Value = serde_json::from_str(rows).expect("table json");
        let ids: Vec<u64> = table["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .map(|row| row["target_id"].as_u64().expect("target id"))
            .collect();
        // 1021 is LASTSRV (a special OFFLINE, ranked first), 1002 is OFFLINE,
        // 1001 is SERVING on a CRITICAL chain, 1011 is SERVING on a healthy
        // chain.
        assert_eq!(ids, vec![1021, 1002, 1001, 1011]);
    }

    #[test]
    fn detail_page_marks_the_chain_status_for_every_target() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = detail_page(&layout_context(), &info, &health, &HashMap::new(), "1001");
        assert!(html.contains("<th>Chain Status</th>"));
        assert!(html.contains(r#"<span class="badge orange">CRITICAL</span>"#));
    }

    #[test]
    fn detail_page_shows_lastsrv_with_the_offline_failure_colour() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = detail_page(&layout_context(), &info, &health, &HashMap::new(), "1021");
        assert!(html.contains(r#"<span class="badge red">LASTSRV</span>"#));
        assert!(!html.contains(r#"<span class="badge red">OFFLINE</span>"#));
    }

    /// Chain 400 has a serving replica (used 800) and a syncing replica (used
    /// 200): the syncing target is 25% recovered.
    fn syncing_info() -> RoutingInfo {
        let mut info = sample_info();
        info.chains.insert(
            "400".to_string(),
            ChainInfo {
                chain_id: 400,
                chain_version: 1,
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
        for (target_id, public_state, used_size) in [
            (4001, PublicTargetState::Serving, 800),
            (4002, PublicTargetState::Syncing, 200),
        ] {
            info.targets.insert(
                target_id.to_string(),
                TargetInfo {
                    target_id,
                    chain_id: 400,
                    public_state,
                    local_state: LocalTargetState::Online,
                    node_id: Some(1),
                    disk_index: Some(0),
                    used_size,
                    ..Default::default()
                },
            );
        }
        info
    }

    #[test]
    fn list_page_exposes_sync_progress_for_syncing_targets() {
        let info = syncing_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &HashMap::new(),
            &HashMap::new(),
        );
        assert!(html.contains(r#""progress_key":"public_state_progress""#));
        assert!(html.contains(r#""public_state":"SYNCING","public_state_progress":25.0"#));
        assert!(html.contains(r#""public_state":"SERVING","public_state_progress":null"#));
    }

    #[test]
    fn detail_page_renders_the_sync_progress_in_the_state_capsule() {
        let info = syncing_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = detail_page(&layout_context(), &info, &health, &HashMap::new(), "4002");
        assert!(html.contains(r#"class="badge yellow badge-sync""#));
        assert!(html.contains("SYNCING"));
        assert!(html.contains("25.0%"));
    }

    #[test]
    fn disk_index_shows_media_type_before_it_when_known() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let space = HashMap::from([(
            1u32,
            crate::state::StorageNodeSpaceInfo {
                disks: vec![hf3fs_client::SpaceInfo {
                    path: "/data/disk0".into(),
                    media_type: hf3fs_client::DiskMediaType::SSD,
                    ..Default::default()
                }],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let html = list_page(&layout_context(), &info, &health, &space, &HashMap::new());
        let rows = html
            .split_once("window.__CT_TABLE__=")
            .expect("table config")
            .1
            .split_once(";</script>")
            .expect("table config end")
            .0;
        let table: serde_json::Value = serde_json::from_str(rows).expect("table json");
        assert!(table["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .any(|column| column["key"] == "disk_index"
                && column["type"] == "disklink"
                && column["media_key"] == "media_type"));
        assert!(table["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .all(|row| row["media_type"] == "SSD"));

        let detail = detail_page(&layout_context(), &info, &health, &space, "1001");
        assert!(detail.contains(r#"class="media-badge is-ssd""#));
        assert!(
            detail.contains(
                r#"<a href="/test/targets?node_id=1&amp;disk_index=0" class="id-link">0</a>"#
            ) || detail.contains(
                r#"<a href="/test/targets?node_id=1&disk_index=0" class="id-link">0</a>"#
            )
        );
    }
}
