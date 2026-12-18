use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};
use crate::state::{ChainHistoryEntry, ChainTargetSnapshot, StorageNodeSpaceInfo};

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

/// Build CR/EC type sets from ec_mappings: returns (cr_chain_ids, ec_chain_ids).
/// These map individual chain IDs (from chain tables) to their type.
fn build_chain_type_maps(
    info: &RoutingInfo,
) -> (
    std::collections::HashSet<u32>,
    std::collections::HashSet<u32>,
) {
    let mut cr_chains: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut ec_chains: std::collections::HashSet<u32> = std::collections::HashSet::new();
    for m in info.cr_ec_mappings.values() {
        // CR chain table
        if let Some(versions) = info.chain_tables.get(&m.cr_chain_table_id.to_string()) {
            if let Some(ct) = components::get_latest_chain_table(versions) {
                for chain_id in &ct.chains {
                    cr_chains.insert(*chain_id);
                }
            }
        }
        // EC chain table
        if let Some(versions) = info.chain_tables.get(&m.ec_chain_table_id.to_string()) {
            if let Some(ct) = components::get_latest_chain_table(versions) {
                for chain_id in &ct.chains {
                    ec_chains.insert(*chain_id);
                }
            }
        }
    }
    (cr_chains, ec_chains)
}

/// One chain table (latest version) whose chain list contains the viewed chain.
struct ChainTableEntry<'a> {
    id: u32,
    version: u32,
    num_chains: usize,
    /// `CR`, `EC`, `CR+EC` (misconfigured overlap) or `-`.
    badge: &'static str,
    description: &'a str,
}

impl ChainTableEntry<'_> {
    fn badge_color(&self) -> &'static str {
        match self.badge {
            "CR" => "green",
            "EC" | "CR+EC" => "yellow",
            _ => "gray",
        }
    }
}

/// Every chain table whose latest version references `chain_id`, ascending by
/// chain-table id. Works for chains that are absent from routing info too,
/// which is what lets the chain detail page cover the old Chain Lookup case.
fn chain_table_entries<'a>(info: &'a RoutingInfo, chain_id: u32) -> Vec<ChainTableEntry<'a>> {
    let mut cr_ct_ids: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut ec_ct_ids: std::collections::HashSet<u32> = std::collections::HashSet::new();
    for m in info.cr_ec_mappings.values() {
        cr_ct_ids.insert(m.cr_chain_table_id);
        ec_ct_ids.insert(m.ec_chain_table_id);
    }

    let mut entries: Vec<ChainTableEntry> = info
        .chain_tables
        .iter()
        .filter_map(|(ct_id_str, versions)| {
            let id: u32 = ct_id_str.parse().ok()?;
            let ct = components::get_latest_chain_table(versions)?;
            if !ct.chains.contains(&chain_id) {
                return None;
            }
            let badge = if cr_ct_ids.contains(&id) && ec_ct_ids.contains(&id) {
                "CR+EC"
            } else if cr_ct_ids.contains(&id) {
                "CR"
            } else if ec_ct_ids.contains(&id) {
                "EC"
            } else {
                "-"
            };
            Some(ChainTableEntry {
                id,
                version: ct.chain_table_version,
                num_chains: ct.chains.len(),
                badge,
                description: &ct.desc,
            })
        })
        .collect();
    entries.sort_by_key(|entry| entry.id);
    entries
}

/// Render chain-table membership as stacked rows: link, type badge, and the
/// table description / size / version that Chain Lookup used to show.
fn chain_tables_rows(entries: &[ChainTableEntry], cluster_prefix: &str) -> String {
    if entries.is_empty() {
        return r#"<span class="muted">—</span>"#.to_string();
    }
    entries
        .iter()
        .map(|entry| {
            let url = format!("{}/chains?ct_id={}", cluster_prefix, entry.id);
            format!(
                r#"<div class="chain-ct-entry"><a href="{url}" class="id-link">{id}</a><span class="badge {color}">{badge}</span><span class="chain-ct-meta">{desc} &middot; {chains} chains &middot; v{version}</span></div>"#,
                id = entry.id,
                color = entry.badge_color(),
                badge = entry.badge,
                desc = components::html_escape(entry.description),
                chains = components::format_count(entry.num_chains),
                version = entry.version,
            )
        })
        .collect::<Vec<_>>()
        .join("")
}

pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    params: &HashMap<String, String>,
    _changed_chain_ids: &std::collections::HashSet<u32>,
) -> String {
    // Optional chain table filter: ?ct_id=<id>
    // If ct_id is specified, only show chains belonging to that chain table (latest version).
    let selected_ct_id: Option<u32> = params.get("ct_id").and_then(|s| s.parse().ok());
    let ct_filter: Option<std::collections::HashSet<u32>> = selected_ct_id.and_then(|ct_id| {
        let versions_map = info.chain_tables.get(&ct_id.to_string())?;
        let ct = components::get_latest_chain_table(versions_map)?;
        Some(ct.chains.iter().copied().collect())
    });

    // Optional status filter: ?fe_status=UNAVAILABLE / UNSERVICEABLE / CRITICAL
    // / SYNCING / PARTIAL.
    let fe_status = params.get("fe_status").map(|s| s.as_str());

    // Build CR/EC type maps.
    let (cr_chains, ec_chains) = build_chain_type_maps(info);

    // Collect all chains; sort by chain_id for stable initial order.
    let mut chains: Vec<(u32, &hf3fs_client::ChainInfo)> = info
        .chains
        .iter()
        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v))
        .filter(|(id, chain)| {
            ct_filter
                .as_ref()
                .is_none_or(|allowed| allowed.contains(id))
                && fe_status.map(|s| health.status(chain) == s).unwrap_or(true)
        })
        .collect();
    // Sort abnormal chains first (by severity), then by chain_id.
    chains
        .sort_by_key(|(id, chain)| (crate::chain_health::status_order(health.status(chain)), *id));

    let mut rows_json = String::from("[");
    for (i, (chain_id, chain)) in chains.iter().enumerate() {
        let cv = chain.chain_version;
        let nt = chain.targets.len();

        // Compute used_size by summing all target used_size values.
        let used_size_bytes: u64 = chain
            .targets
            .iter()
            .filter_map(|ct| {
                info.targets
                    .get(&ct.target_id.to_string())
                    .map(|t| t.used_size)
            })
            .sum();

        // CR/EC type
        let chain_type = if cr_chains.contains(chain_id) && ec_chains.contains(chain_id) {
            "CR+EC"
        } else if cr_chains.contains(chain_id) {
            "CR"
        } else if ec_chains.contains(chain_id) {
            "EC"
        } else {
            "-"
        };

        // Derived status: UNAVAILABLE → CRITICAL (no redundancy left) →
        // SYNCING → PARTIAL → SERVING.
        let chain_status = health.status(chain);

        // Build targets as a JSON array of {id, state} objects.
        let mut targets_arr = String::from("[");
        for (j, ct) in chain.targets.iter().enumerate() {
            if j > 0 {
                targets_arr.push(',');
            }
            let state = components::public_state_str(&ct.public_state);
            // Recovery progress of a SYNCING target; rendered inside the state
            // capsule by table.js.
            let progress = health
                .target_sync_progress(ct.target_id)
                .map(|pct| format!(r#","progress":{pct:.1}"#))
                .unwrap_or_default();
            targets_arr.push_str(&format!(
                r#"{{"id":{tid},"state":"{state}"{progress}}}"#,
                tid = ct.target_id,
                state = state,
                progress = progress,
            ));
        }
        targets_arr.push(']');

        if i > 0 {
            rows_json.push(',');
        }
        rows_json.push_str(&format!(
            concat!(
                r#"{{"#,
                r#""chain_id":{chain_id},"#,
                r#""version":{cv},"#,
                r#""num_targets":{nt},"#,
                r#""used_size":{used_size_bytes},"#,
                r#""chain_type":"{chain_type}","#,
                r#""status":"{chain_status}","#,
                r#""targets":{targets_arr}"#,
                r#"}}"#,
            ),
            chain_id = chain_id,
            cv = cv,
            nt = nt,
            used_size_bytes = used_size_bytes,
            chain_type = chain_type,
            chain_status = chain_status,
            targets_arr = targets_arr,
        ));
    }
    rows_json.push(']');

    let columns_json = concat!(
        r#"["#,
        r#"{"key":"chain_id","label":"Chain ID","type":"link","entity":"chains"},"#,
        r#"{"key":"version","label":"Version","type":"id"},"#,
        r#"{"key":"num_targets","label":"Num Targets","type":"id"},"#,
        r#"{"key":"used_size","label":"Used Size","type":"bytes"},"#,
        r#"{"key":"chain_type","label":"Type","type":"enum","values":["CR","EC","CR+EC","-"]},"#,
        r#"{"key":"status","label":"Status","type":"enum","values":["UNAVAILABLE","UNSERVICEABLE","CRITICAL","SYNCING","PARTIAL","SERVING"]},"#,
        r#"{"key":"targets","label":"Targets","type":"targets"}"#,
        r#"]"#
    );

    let cluster_prefix_js = js_str(ctx.cluster_prefix);

    // Chain-table selector plus a chain-id jump box (the entry point that the
    // removed Chain Lookup page used to provide).
    let chains_base_url = format!("{}/chains", ctx.cluster_prefix);
    let filter_bar = build_filter_bar(info, selected_ct_id, &chains_base_url);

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

/// Build the Chains filter bar: chain-table selector plus a chain-id jump box
/// (the entry point the removed Chain Lookup page used to provide).
fn build_filter_bar(info: &RoutingInfo, selected_ct_id: Option<u32>, base_url: &str) -> String {
    let mut ct_ids: Vec<u32> = info
        .chain_tables
        .keys()
        .filter_map(|k| k.parse::<u32>().ok())
        .collect();
    ct_ids.sort();

    let escaped_base = components::html_escape(base_url);
    let mut options = format!(
        r#"<option value="{escaped_base}"{}>All Chain Tables</option>"#,
        if selected_ct_id.is_none() {
            " selected"
        } else {
            ""
        }
    );
    for ct_id in &ct_ids {
        let url = format!("{}?ct_id={}", base_url, ct_id);
        let escaped_url = components::html_escape(&url);
        let selected = if selected_ct_id == Some(*ct_id) {
            " selected"
        } else {
            ""
        };
        options.push_str(&format!(
            r#"<option value="{escaped_url}"{selected}>Chain Table {ct_id}</option>"#,
        ));
    }

    // The jump box rewrites its action to /chains/<id> and only accepts
    // decimal chain ids; it degrades to a no-op submit for anything else.
    let js_base = base_url.replace('\\', "\\\\").replace('\'', "\\'");
    format!(
        r#"<div class="page-filters">
  <label class="filter-label">Chain Table:</label>
  <select class="filter-select" onchange="window.location.href=this.value">
    {options}
  </select>
  <form class="chain-jump" method="GET" action="{escaped_base}" onsubmit="var v=this.chain_id.value.trim();if(!/^[0-9]+$/.test(v)){{this.chain_id.focus();return false;}}this.action='{js_base}/'+v;return true;">
    <label class="filter-label" for="chain-jump-input">Chain ID:</label>
    <input id="chain-jump-input" class="filter-input mono" type="text" name="chain_id" inputmode="numeric" autocomplete="off" placeholder="Jump to chain ID">
    <button class="btn btn-sm btn-secondary" type="submit">Go</button>
  </form>
</div>"#,
    )
}

#[allow(clippy::too_many_arguments)]
pub fn detail_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    id: &str,
    params: &HashMap<String, String>,
    history: &[ChainHistoryEntry],
    history_total: usize,
    history_offset: usize,
    history_page_size: usize,
) -> String {
    let chain_id: u32 = id.parse().unwrap_or(0);
    let table_entries = chain_table_entries(info, chain_id);

    // CR↔EC mapping comparison: only rendered for chains that belong to the
    // CR or EC side of at least one EC mapping.
    let mapping_section =
        super::chain_mapping::render_section(info, &health, chain_id, params, ctx.cluster_prefix);

    // A chain can still be referenced by chain tables (and mappings) after it
    // has disappeared from routing info. Keep the page useful in that case
    // instead of returning a bare 404 — this is the case the former Chain
    // Lookup page covered.
    let Some(chain) = info.chains.get(id) else {
        if table_entries.is_empty() && mapping_section.is_empty() {
            return components::not_found_page(ctx, "Chain", id);
        }
        return render_unlisted_chain_page(
            ctx,
            id,
            chain_id,
            params,
            &table_entries,
            &mapping_section,
            history,
            history_total,
            history_offset,
            history_page_size,
        );
    };

    let cv = chain.chain_version;
    let nt = chain.targets.len();
    let chain_tables_value = chain_tables_rows(&table_entries, ctx.cluster_prefix);
    let status_badge = components::status_badge(health.status(chain));

    // Chain info card.
    let info_card = format!(
        r#"<div class="detail-card">
  <h3>Chain Info</h3>
  <div class="detail-row"><div class="label">Chain ID</div><div class="value">{chain_id}</div></div>
  <div class="detail-row"><div class="label">Status</div><div class="value">{status_badge}</div></div>
  <div class="detail-row"><div class="label">Version</div><div class="value">{cv}</div></div>
  <div class="detail-row"><div class="label">Num Targets</div><div class="value">{nt}</div></div>
  <div class="detail-row"><div class="label">Chain Tables</div><div class="value">{chain_tables_value}</div></div>
  <div class="detail-row"><div class="label">History Records</div><div class="value">{history_total}</div></div>
</div>"#,
    );

    // Targets table using the shared helper.
    let targets_table = components::render_chain_targets_table(
        chain,
        info,
        health,
        space_info,
        None,
        ctx.cluster_prefix,
        health.status(chain),
    );

    // Preferred target order.
    let preferred_section = if chain.preferred_target_order.is_empty() {
        String::new()
    } else {
        let order = chain
            .preferred_target_order
            .iter()
            .map(|tid| components::target_link(ctx.cluster_prefix, *tid))
            .collect::<Vec<_>>()
            .join(" &rarr; ");
        format!(
            r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Preferred Target Order</h3>
  <div style="padding: 8px 0; font-size: 14px;">{order}</div>
</div>"#,
        )
    };

    // History section.
    let history_section = render_history_section(
        id,
        params,
        history,
        history_total,
        history_offset,
        history_page_size,
        Some(chain),
        ctx.cluster_prefix,
    );

    let back_url = format!("{}/chains", ctx.cluster_prefix);
    let content = format!(
        r#"<div class="header">
  <h1>Chain {chain_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to Chains</a></div>
</div>
<div class="detail-grid">
  {info_card}
</div>
{targets_table}
{mapping_section}
{preferred_section}
{history_section}"#,
    );

    components::layout(ctx, &content)
}

/// Detail page for a chain that is still referenced by chain tables but is
/// absent from the current routing-info snapshot.
#[allow(clippy::too_many_arguments)]
fn render_unlisted_chain_page(
    ctx: &LayoutContext,
    id: &str,
    chain_id: u32,
    params: &HashMap<String, String>,
    table_entries: &[ChainTableEntry],
    mapping_section: &str,
    history: &[ChainHistoryEntry],
    history_total: usize,
    history_offset: usize,
    history_page_size: usize,
) -> String {
    let chain_tables_value = chain_tables_rows(table_entries, ctx.cluster_prefix);
    let info_card = format!(
        r#"<div class="detail-card">
  <h3>Chain Info</h3>
  <div class="detail-row"><div class="label">Chain ID</div><div class="value">{chain_id}</div></div>
  <div class="detail-row"><div class="label">Status</div><div class="value"><span class="badge yellow">NOT IN ROUTING INFO</span></div></div>
  <div class="detail-row"><div class="label">Note</div><div class="value"><span class="chain-ct-meta">This chain is not part of the current routing-info snapshot, but it is still referenced by the chain tables and CR&harr;EC mappings below.</span></div></div>
  <div class="detail-row"><div class="label">Chain Tables</div><div class="value">{chain_tables_value}</div></div>
  <div class="detail-row"><div class="label">History Records</div><div class="value">{history_total}</div></div>
</div>"#,
    );

    let history_section = if history_total == 0 {
        String::new()
    } else {
        render_history_section(
            id,
            params,
            history,
            history_total,
            history_offset,
            history_page_size,
            None,
            ctx.cluster_prefix,
        )
    };

    let back_url = format!("{}/chains", ctx.cluster_prefix);
    let content = format!(
        r#"<div class="header">
  <h1>Chain {chain_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to Chains</a></div>
</div>
<div class="detail-grid">
  {info_card}
</div>
{mapping_section}
{history_section}"#,
    );

    components::layout(ctx, &content)
}

// ---------------------------------------------------------------------------
// Chain history rendering
// ---------------------------------------------------------------------------

fn render_history_targets(
    targets: &[ChainTargetSnapshot],
    current_chain: Option<&hf3fs_client::ChainInfo>,
    cluster_prefix: &str,
) -> String {
    if targets.is_empty() {
        return "<span style=\"color:#94a3b8\">\u{2014}</span>".to_string();
    }

    // Build color map from current chain target positions.
    let mut color_map = std::collections::HashMap::new();
    if let Some(current) = current_chain {
        let total_current = current.targets.len();
        for (i, ct) in current.targets.iter().enumerate() {
            let css_class = components::role_css_class(i, total_current);
            color_map.insert(ct.target_id, css_class);
        }
    }

    let total = targets.len();
    let mut parts = Vec::new();
    for (i, t) in targets.iter().enumerate() {
        if i > 0 {
            parts.push(r#"<span class="hist-arrow">&rarr;</span>"#.to_string());
        }

        let role = components::target_role(i, total);

        // Get CSS class: prefer current chain color, fall back to history position.
        let css_class = color_map
            .get(&t.target_id)
            .copied()
            .unwrap_or_else(|| components::role_css_class(i, total));

        let badge = components::status_badge(&t.public_state);
        let tid = t.target_id;
        parts.push(format!(
            r#"<span class="hist-node {css_class}">
  <span class="hist-role">{role}</span>
  <a href="{cluster_prefix}/targets/{tid}" class="id-link">{tid}</a>
  {badge}
</span>"#,
        ));
    }
    format!(r#"<div class="hist-chain-viz">{}</div>"#, parts.join(""))
}

#[allow(clippy::too_many_arguments)]
fn render_history_section(
    chain_id_str: &str,
    _params: &HashMap<String, String>,
    history: &[ChainHistoryEntry],
    history_total: usize,
    history_offset: usize,
    history_page_size: usize,
    current_chain: Option<&hf3fs_client::ChainInfo>,
    cluster_prefix: &str,
) -> String {
    if history_total == 0 {
        return r#"<div class="section-header"><h3>Version History</h3></div>
<div class="history-empty">No version changes recorded yet. History is collected automatically on each routing info refresh.</div>"#.to_string();
    }

    let mut rows = String::new();
    for entry in history {
        let targets: Vec<ChainTargetSnapshot> =
            serde_json::from_str(&entry.targets_json).unwrap_or_default();
        let targets_viz = render_history_targets(&targets, current_chain, cluster_prefix);
        let ver = entry.chain_version;
        let ts = &entry.recorded_at;
        rows.push_str(&format!(
            r#"<div class="history-entry">
  <div class="history-meta">
    <span class="history-version">v{ver}</span>
    <span class="history-time">{ts}</span>
  </div>
  <div class="history-targets">{targets_viz}</div>
</div>"#,
        ));
    }

    // Pagination controls.
    let has_prev = history_offset > 0;
    let has_next = history_offset + history_page_size < history_total;
    let prev_offset = history_offset.saturating_sub(history_page_size);
    let next_offset = history_offset + history_page_size;

    let showing_from = history_offset + 1;
    let showing_to = (history_offset + history.len()).min(history_total);

    let prev_btn = if has_prev {
        format!(
            r#"<a href="{cluster_prefix}/chains/{chain_id_str}?h_offset={prev_offset}" class="btn btn-secondary">&larr; Newer</a>"#,
        )
    } else {
        r#"<span class="btn btn-secondary disabled">&larr; Newer</span>"#.to_string()
    };

    let next_btn = if has_next {
        format!(
            r#"<a href="{cluster_prefix}/chains/{chain_id_str}?h_offset={next_offset}" class="btn btn-secondary">Older &rarr;</a>"#,
        )
    } else {
        r#"<span class="btn btn-secondary disabled">Older &rarr;</span>"#.to_string()
    };

    format!(
        r#"<div class="section-header">
  <h3>Version History</h3>
  <span class="count-info">Showing {showing_from}&ndash;{showing_to} of {history_total} records</span>
</div>
<div class="history-list">
{rows}
</div>
<div class="history-pagination">
  {prev_btn}
  {next_btn}
</div>"#,
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{
        ChainInfo, ChainTable, ChainTargetInfo, CrEcMappingInfo, EncodingArgs, TargetInfo,
    };

    /// Chain 100 is in routing info; chain 101 is only referenced by chain
    /// table 10 (the unlisted case); chain 999 is unknown. Chain table 10 is
    /// the CR side of mapping 0 and chain table 20 its EC side (2+1 encoding).
    fn sample_info() -> RoutingInfo {
        let chain_tables = HashMap::from([
            (
                "10".to_string(),
                HashMap::from([(
                    "1".to_string(),
                    ChainTable {
                        chain_table_id: 10,
                        chain_table_version: 1,
                        chains: vec![100, 101, 102, 103, 104, 105],
                        desc: "cr_test".to_string(),
                    },
                )]),
            ),
            (
                "20".to_string(),
                HashMap::from([(
                    "1".to_string(),
                    ChainTable {
                        chain_table_id: 20,
                        chain_table_version: 1,
                        chains: vec![200, 201, 202, 203, 204, 205],
                        desc: "ec_test".to_string(),
                    },
                )]),
            ),
        ]);

        let chains = HashMap::from([
            (
                "100".to_string(),
                ChainInfo {
                    chain_id: 100,
                    chain_version: 3,
                    targets: vec![
                        ChainTargetInfo {
                            target_id: 1001,
                            ..Default::default()
                        },
                        ChainTargetInfo {
                            target_id: 1002,
                            ..Default::default()
                        },
                    ],
                    ..Default::default()
                },
            ),
            // One serving copy left on a two-target chain: CRITICAL.
            (
                "300".to_string(),
                ChainInfo {
                    chain_id: 300,
                    chain_version: 1,
                    targets: vec![
                        ChainTargetInfo {
                            target_id: 3001,
                            public_state: hf3fs_client::PublicTargetState::Serving,
                        },
                        ChainTargetInfo {
                            target_id: 3002,
                            public_state: hf3fs_client::PublicTargetState::Offline,
                        },
                    ],
                    ..Default::default()
                },
            ),
            // Healthy two-target chain.
            (
                "301".to_string(),
                ChainInfo {
                    chain_id: 301,
                    chain_version: 1,
                    targets: vec![
                        ChainTargetInfo {
                            target_id: 3011,
                            public_state: hf3fs_client::PublicTargetState::Serving,
                        },
                        ChainTargetInfo {
                            target_id: 3012,
                            public_state: hf3fs_client::PublicTargetState::Serving,
                        },
                    ],
                    ..Default::default()
                },
            ),
        ]);

        let cr_ec_mappings = HashMap::from([(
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
            chain_tables,
            cr_ec_mappings,
            ..Default::default()
        }
    }

    fn layout_context() -> LayoutContext<'static> {
        LayoutContext {
            title: "Chains",
            active_page: "chains",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/chains",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        }
    }

    fn detail(info: &RoutingInfo, id: &str) -> String {
        let health = crate::chain_health::ChainHealth::from_routing_info(info);
        detail_page(
            &layout_context(),
            info,
            &health,
            &HashMap::new(),
            id,
            &HashMap::new(),
            &[],
            0,
            0,
            10,
        )
    }

    #[test]
    fn list_page_exposes_chain_id_jump_box() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &HashMap::new(),
            &Default::default(),
        );
        assert!(html.contains(r#"id="chain-jump-input""#));
        assert!(html.contains("Jump to chain ID"));
        assert!(html.contains("Chain Table 10"));
        assert!(html.contains("All Chain Tables"));
    }

    #[test]
    fn detail_page_renders_mapping_and_table_metadata() {
        let html = detail(&sample_info(), "100");
        assert!(html.contains("CR &harr; EC Mapping"));
        assert!(html.contains("chain-ct-entry"));
        assert!(html.contains("cr_test"));
        assert!(html.contains("/chains?ct_id=20"));
        assert!(html.contains("Target ID"));
        assert!(html.contains("Chain Status"));
        assert!(!html.contains("NOT IN ROUTING INFO"));
    }

    #[test]
    fn detail_page_covers_chain_missing_from_routing_info() {
        let html = detail(&sample_info(), "101");
        assert!(html.contains("NOT IN ROUTING INFO"));
        assert!(html.contains("cr_test"));
        assert!(html.contains("CR &harr; EC Mapping"));
        assert!(!html.contains("not found in routing info"));
        // No routing chain means no target table for the chain itself.
        assert!(!html.contains("Target ID"));
    }

    #[test]
    fn detail_page_still_404s_for_unknown_chain() {
        let html = detail(&sample_info(), "999");
        assert!(html.contains("not found in routing info"));
        assert!(!html.contains("CR &harr; EC Mapping"));
    }

    #[test]
    fn detail_page_shows_the_critical_status() {
        let html = detail(&sample_info(), "300");
        assert!(html.contains(r#"<span class="badge orange">CRITICAL</span>"#));
        assert!(html.contains("Status"));
    }

    #[test]
    fn chain_list_sorts_critical_after_unavailable_and_before_healthy() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &HashMap::new(),
            &Default::default(),
        );
        assert!(html.contains(r#""status":"CRITICAL""#));
        let unavailable = html.find(r#""chain_id":100,"#).expect("unavailable row");
        let critical = html.find(r#""chain_id":300,"#).expect("critical row");
        let serving = html.find(r#""chain_id":301,"#).expect("serving row");
        assert!(
            unavailable < critical && critical < serving,
            "rows must be ordered UNAVAILABLE, CRITICAL, SERVING"
        );
    }

    /// Chain 400 has a serving replica (used 800) and a syncing replica (used
    /// 200): the syncing target is 25% recovered.
    #[test]
    fn list_and_detail_show_sync_progress_for_syncing_targets() {
        let mut info = sample_info();
        info.chains.insert(
            "400".to_string(),
            ChainInfo {
                chain_id: 400,
                chain_version: 1,
                targets: vec![
                    ChainTargetInfo {
                        target_id: 4001,
                        public_state: hf3fs_client::PublicTargetState::Serving,
                    },
                    ChainTargetInfo {
                        target_id: 4002,
                        public_state: hf3fs_client::PublicTargetState::Syncing,
                    },
                ],
                ..Default::default()
            },
        );
        for (target_id, used_size) in [(4001u64, 800u64), (4002, 200)] {
            info.targets.insert(
                target_id.to_string(),
                TargetInfo {
                    target_id,
                    chain_id: 400,
                    used_size,
                    ..Default::default()
                },
            );
        }
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &HashMap::new(),
            &Default::default(),
        );
        assert!(html.contains(r#""id":4002,"state":"SYNCING","progress":25.0"#));
        assert!(
            html.contains(r#""id":4001,"state":"SERVING"}"#),
            "serving targets carry no progress"
        );

        let html = detail(&info, "400");
        assert!(html.contains(r#"class="badge yellow badge-sync""#));
        assert!(html.contains("25.0%"));
    }
}
