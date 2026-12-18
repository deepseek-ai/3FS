//! CR ↔ EC mapping comparison for the chain detail page.
//!
//! A CR↔EC mapping pairs one CR chain table with one EC chain table: every
//! block of `cr_group_size` consecutive CR chains holds the data that the
//! mapping erasure-codes into one group of EC chains
//! (`data_fragments + parity_fragments` of them). The chain detail page uses
//! this module to show, for one chain, the exact group it belongs to on both
//! sides of that transform, with the viewed chain highlighted and the health
//! of every member chain summarised.

use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components;

/// One CR↔EC mapping that the viewed chain takes part in.
struct MappingView {
    mapping_id: u32,
    cr_ct: u32,
    ec_ct: u32,
    cr_ct_version: u32,
    ec_ct_version: u32,
    cr_ct_chains: usize,
    ec_ct_chains: usize,
    cr_group_size: usize,
    data_fragments: usize,
    parity_fragments: usize,
    encoding: &'static str,
    cr_chains: Vec<u32>,
    ec_chains: Vec<u32>,
    /// The viewed chain is one of the CR chains in this mapping.
    on_cr_side: bool,
    /// The viewed chain is one of the EC chains in this mapping.
    on_ec_side: bool,
    /// Number of CR groups in the CR chain table.
    num_groups: usize,
    /// Number of EC chains that encode one CR group.
    ec_per_group: usize,
    /// Group that contains the viewed chain (0-based).
    own_group: usize,
}

/// Chain table version referenced by a mapping. Falls back to the newest
/// loaded version only when the exact version is missing.
fn chain_table<'a>(
    info: &'a RoutingInfo,
    ct_id: u32,
    version: u32,
) -> Option<&'a hf3fs_client::ChainTable> {
    let versions = info.chain_tables.get(&ct_id.to_string())?;
    versions
        .get(&version.to_string())
        .or_else(|| components::get_latest_chain_table(versions))
}

/// Resolve every mapping the chain takes part in, in mapping-id order.
fn resolve(info: &RoutingInfo, chain_id: u32) -> Vec<MappingView> {
    let mut mappings: Vec<&hf3fs_client::CrEcMappingInfo> = info.cr_ec_mappings.values().collect();
    mappings.sort_by_key(|m| m.cr_ec_mapping_id);

    let mut views = Vec::new();
    for m in mappings {
        let cr_table = chain_table(info, m.cr_chain_table_id, m.cr_chain_table_version);
        let ec_table = chain_table(info, m.ec_chain_table_id, m.ec_chain_table_version);
        let cr_pos = cr_table.and_then(|ct| ct.chains.iter().position(|c| *c == chain_id));
        let ec_pos = ec_table.and_then(|ct| ct.chains.iter().position(|c| *c == chain_id));
        if cr_pos.is_none() && ec_pos.is_none() {
            continue;
        }

        let cr_chains = cr_table.map(|ct| ct.chains.clone()).unwrap_or_default();
        let ec_chains = ec_table.map(|ct| ct.chains.clone()).unwrap_or_default();
        let cr_group_size = m.cr_group_size.max(1) as usize;
        let num_groups = cr_chains.len().div_ceil(cr_group_size);
        let expected_fragments =
            m.encoding_args.data_fragments as usize + m.encoding_args.parity_fragments as usize;
        // Normally every group erases into exactly `data + parity` EC chains.
        // Fall back to an even split when the two tables are inconsistent.
        let ec_per_group = if num_groups == 0 || ec_chains.len() < num_groups {
            0
        } else if expected_fragments > 0 && expected_fragments * num_groups == ec_chains.len() {
            expected_fragments
        } else {
            ec_chains.len() / num_groups
        };
        let own_group = match cr_pos {
            Some(pos) => pos / cr_group_size,
            None if ec_per_group > 0 => ec_pos.unwrap_or(0) / ec_per_group,
            None => 0,
        };

        views.push(MappingView {
            mapping_id: m.cr_ec_mapping_id,
            cr_ct: m.cr_chain_table_id,
            ec_ct: m.ec_chain_table_id,
            cr_ct_version: m.cr_chain_table_version,
            ec_ct_version: m.ec_chain_table_version,
            cr_ct_chains: cr_chains.len(),
            ec_ct_chains: ec_chains.len(),
            cr_group_size,
            data_fragments: m.encoding_args.data_fragments as usize,
            parity_fragments: m.encoding_args.parity_fragments as usize,
            encoding: components::encoding_type_str(&m.encoding_args.encoding_type),
            cr_chains,
            ec_chains,
            on_cr_side: cr_pos.is_some(),
            on_ec_side: ec_pos.is_some(),
            num_groups,
            ec_per_group,
            own_group,
        });
    }
    views
}

/// Derived chain status (including `CRITICAL`), or `MISSING` when the chain is
/// absent from routing info.
fn chain_state(
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    chain_id: u32,
) -> &'static str {
    match info.chains.get(&chain_id.to_string()) {
        Some(chain) => health.status(chain),
        None => "MISSING",
    }
}

fn state_color(state: &str) -> &'static str {
    match state {
        "MISSING" => "red",
        other => components::status_color(other),
    }
}

fn state_badge(state: &str) -> String {
    if state == "MISSING" {
        r#"<span class="badge red">NOT IN ROUTING</span>"#.to_string()
    } else {
        components::status_badge(state)
    }
}

/// Whether the chain's own replicas are all SERVING. Lane health counts use
/// this physical view, so a chain that is `CRITICAL` because of its EC group
/// still counts as serving.
fn chain_serving(info: &RoutingInfo, chain_id: u32) -> bool {
    info.chains
        .get(&chain_id.to_string())
        .is_some_and(|chain| crate::chain_health::base_status(chain) == "SERVING")
}

/// Count chains whose own replicas are fully serving.
fn serving_count(info: &RoutingInfo, chains: &[u32]) -> usize {
    chains.iter().filter(|id| chain_serving(info, **id)).count()
}

fn serving_class(serving: usize, total: usize) -> &'static str {
    if serving == total {
        "is-ok"
    } else if serving > 0 {
        "is-warn"
    } else {
        "is-bad"
    }
}

fn frag_span(prefix: &str, count: usize) -> String {
    match count {
        0 => String::new(),
        1 => format!("{prefix}0"),
        n => format!("{prefix}0&ndash;{prefix}{}", n - 1),
    }
}

fn chain_link(cluster_prefix: &str, chain_id: u32) -> String {
    format!(r#"<a class="xm-chain" href="{cluster_prefix}/chains/{chain_id}">{chain_id}</a>"#)
}

/// URL of this chain detail page, optionally pinned to a mapping and group.
fn detail_url(
    cluster_prefix: &str,
    chain_id: u32,
    mapping_id: u32,
    group: Option<usize>,
) -> String {
    let mut url = format!("{cluster_prefix}/chains/{chain_id}?m={mapping_id}");
    if let Some(group) = group {
        url.push_str(&format!("&mg={group}"));
    }
    url
}

fn health_chip(class: &str, icon: &str, label: &str) -> String {
    format!(
        r##"<span class="xm-health-chip {class}"><svg class="icon" aria-hidden="true" focusable="false"><use href="#i-{icon}"/></svg>{label}</span>"##,
    )
}

fn render_cr_lane(
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    view: &MappingView,
    chain_id: u32,
    cr_start: usize,
    cr_slice: &[u32],
    cluster_prefix: &str,
) -> String {
    let mut items = String::new();
    for (i, member) in cr_slice.iter().enumerate() {
        let state = chain_state(info, health, *member);
        let current = view.on_cr_side && *member == chain_id;
        let current_tag = if current {
            r#"<span class="xm-current-tag">this chain</span>"#
        } else {
            ""
        };
        items.push_str(&format!(
            r#"<li class="xm-cr-item{current}" title="CR chain {member} · {state}"{aria}>
  <span class="xm-rank">{rank}</span>
  {link}
  <span class="xm-cr-side">{current_tag}{badge}</span>
</li>"#,
            current = if current { " is-current" } else { "" },
            aria = if current {
                r#" aria-current="true""#
            } else {
                ""
            },
            rank = i + 1,
            link = chain_link(cluster_prefix, *member),
            badge = state_badge(state),
        ));
    }

    let hint = if cr_slice.is_empty() {
        String::new()
    } else {
        format!(
            r#"<div class="xm-lane-hint">positions {}&ndash;{} of {} in the CR table</div>"#,
            components::format_count(cr_start),
            components::format_count(cr_start + cr_slice.len() - 1),
            components::format_count(view.cr_ct_chains),
        )
    };
    let serving = serving_count(info, cr_slice);
    format!(
        r#"<section class="xm-lane xm-lane-cr">
  <header class="xm-lane-head">
    <span class="xm-lane-title"><span class="xm-side-dot cr"></span>CR group</span>
    <span class="xm-lane-count {class}">{serving}/{total} serving</span>
  </header>
  {hint}
  <ol class="xm-cr-list">{items}</ol>
</section>"#,
        class = serving_class(serving, cr_slice.len()),
        total = cr_slice.len(),
    )
}

fn render_ec_lane(
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    view: &MappingView,
    chain_id: u32,
    ec_start: usize,
    ec_slice: &[u32],
    cluster_prefix: &str,
) -> String {
    let mut items = String::new();
    for (i, member) in ec_slice.iter().enumerate() {
        let state = chain_state(info, health, *member);
        let (tag, kind) = if i < view.data_fragments {
            (format!("D{i}"), "is-data")
        } else {
            (format!("P{}", i - view.data_fragments), "is-parity")
        };
        let current = view.on_ec_side && *member == chain_id;
        items.push_str(&format!(
            r#"<li class="xm-ec-item {kind}{current}" title="EC chain {member} · {state}"{aria}>
  <span class="xm-frag-tag">{tag}</span>
  {link}
  <span class="xm-dot is-{color}" role="img" aria-label="{state}"></span>
</li>"#,
            current = if current { " is-current" } else { "" },
            aria = if current {
                r#" aria-current="true""#
            } else {
                ""
            },
            color = state_color(state),
            link = chain_link(cluster_prefix, *member),
        ));
    }

    let hint = if ec_slice.is_empty() {
        String::new()
    } else {
        let mut role = frag_span("D", view.data_fragments);
        if !role.is_empty() {
            role.push_str(" data");
        }
        let parity = frag_span("P", view.parity_fragments);
        if !parity.is_empty() {
            if !role.is_empty() {
                role.push_str(" &middot; ");
            }
            role.push_str(&format!("{parity} parity"));
        }
        format!(
            r#"<div class="xm-lane-hint">positions {}&ndash;{} of {} &middot; {role}</div>"#,
            components::format_count(ec_start),
            components::format_count(ec_start + ec_slice.len() - 1),
            components::format_count(view.ec_ct_chains),
        )
    };
    let serving = serving_count(info, ec_slice);
    format!(
        r#"<section class="xm-lane xm-lane-ec">
  <header class="xm-lane-head">
    <span class="xm-lane-title"><span class="xm-side-dot ec"></span>EC replica chains</span>
    <span class="xm-lane-count {class}">{serving}/{total} serving</span>
  </header>
  {hint}
  <ol class="xm-ec-grid">{items}</ol>
</section>"#,
        class = serving_class(serving, ec_slice.len()),
        total = ec_slice.len(),
    )
}

pub fn render_section(
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    chain_id: u32,
    params: &HashMap<String, String>,
    cluster_prefix: &str,
) -> String {
    let views = resolve(info, chain_id);
    if views.is_empty() {
        return String::new();
    }

    let requested_mapping = params.get("m").and_then(|s| s.parse::<u32>().ok());
    let view = requested_mapping
        .and_then(|id| views.iter().find(|v| v.mapping_id == id))
        .unwrap_or(&views[0]);

    // Optional group override: lets operators browse neighbouring groups of
    // the same mapping without leaving the chain detail page.
    let requested_group = params.get("mg").and_then(|s| s.parse::<usize>().ok());
    let shown_group = requested_group
        .filter(|g| *g < view.num_groups.max(1))
        .unwrap_or(view.own_group);

    let cr_start = (shown_group * view.cr_group_size).min(view.cr_chains.len());
    let cr_slice: Vec<u32> = view.cr_chains[cr_start..]
        .iter()
        .take(view.cr_group_size)
        .copied()
        .collect();
    let (ec_start, ec_slice): (usize, Vec<u32>) = if view.ec_per_group == 0 {
        (0, Vec::new())
    } else {
        let start = (shown_group * view.ec_per_group).min(view.ec_chains.len());
        let slice = view.ec_chains[start..]
            .iter()
            .take(view.ec_per_group)
            .copied()
            .collect();
        (start, slice)
    };

    // Mapping selector (only useful when the chain belongs to several).
    let tabs = if views.len() > 1 {
        let mut tabs = String::new();
        for v in &views {
            let active = if v.mapping_id == view.mapping_id {
                " active"
            } else {
                ""
            };
            tabs.push_str(&format!(
                r#"<a class="xm-tab{active}" href="{}">Mapping {}</a>"#,
                components::html_escape(&format!(
                    "{cluster_prefix}/chains/{chain_id}?m={}",
                    v.mapping_id
                )),
                v.mapping_id,
            ));
        }
        format!(r#"<div class="xm-tabs">{tabs}</div>"#)
    } else {
        String::new()
    };

    // Side of the mapping that the viewed chain sits on.
    let (role_label, role_class) = match (view.on_cr_side, view.on_ec_side) {
        (true, true) => ("CR + EC (overlap)", "red"),
        (true, false) => ("CR side", "green"),
        (false, true) => ("EC side", "yellow"),
        (false, false) => ("-", "gray"),
    };

    let cr_ct_link = format!(
        r#"<a class="id-link" href="{cluster_prefix}/chains?ct_id={}">{}</a>"#,
        view.cr_ct, view.cr_ct
    );
    let ec_ct_link = format!(
        r#"<a class="id-link" href="{cluster_prefix}/chains?ct_id={}">{}</a>"#,
        view.ec_ct, view.ec_ct
    );
    let facts = format!(
        r#"<div class="xm-facts">
  <div class="xm-fact"><span class="k">Viewed chain</span><span class="v"><span class="badge {role_class}">{role_label}</span>{state_badge}<span class="xm-muted">group {own_group}</span></span></div>
  <div class="xm-fact"><span class="k">Erasure coding</span><span class="v">{encoding}<span class="xm-muted">{data}+{parity}</span></span></div>
  <div class="xm-fact"><span class="k">CR group size</span><span class="v">{cr_group_size}<span class="xm-muted">chains</span></span></div>
  <div class="xm-fact"><span class="k">CR chain table</span><span class="v">{cr_ct_link}<span class="xm-muted">v{cr_ver} · {cr_chains} chains</span></span></div>
  <div class="xm-fact"><span class="k">EC chain table</span><span class="v">{ec_ct_link}<span class="xm-muted">v{ec_ver} · {ec_chains} chains</span></span></div>
</div>"#,
        own_group = view.own_group,
        state_badge = state_badge(chain_state(info, health, chain_id)),
        encoding = view.encoding,
        data = view.data_fragments,
        parity = view.parity_fragments,
        cr_group_size = view.cr_group_size,
        cr_ver = view.cr_ct_version,
        cr_chains = components::format_count(view.cr_ct_chains),
        ec_ver = view.ec_ct_version,
        ec_chains = components::format_count(view.ec_ct_chains),
    );

    let flow = if view.num_groups == 0 {
        r#"<div class="xm-empty">The CR chain table of this mapping is empty, so the CR group that produced this EC chain cannot be derived.</div>"#
            .to_string()
    } else {
        format!(
            r#"<div class="xm-flow">
  {cr_lane}
  <div class="xm-bridge" aria-hidden="true">
    <span class="xm-bridge-pill">{data}+{parity}</span>
    <span class="xm-bridge-line"></span>
    <span class="xm-bridge-note">erasure <br>coding</span>
  </div>
  {ec_lane}
</div>"#,
            cr_lane = render_cr_lane(
                info,
                health,
                view,
                chain_id,
                cr_start,
                &cr_slice,
                cluster_prefix
            ),
            ec_lane = render_ec_lane(
                info,
                health,
                view,
                chain_id,
                ec_start,
                &ec_slice,
                cluster_prefix
            ),
            data = view.data_fragments,
            parity = view.parity_fragments,
        )
    };

    // Per-group health: EC reads need at least `data_fragments` healthy
    // chains; CR writes need the whole CR group.
    let ec_serving = serving_count(info, &ec_slice);
    let ec_total = ec_slice.len();
    let cr_serving = serving_count(info, &cr_slice);
    let cr_total = cr_slice.len();
    let ec_ok = ec_total == 0 || ec_serving >= view.data_fragments;
    let ec_warn = ec_serving < ec_total;
    let cr_ok = cr_total == 0 || cr_serving == cr_total;
    let mut health = String::new();
    if cr_total > 0 {
        let class = if cr_ok {
            "is-ok"
        } else if cr_serving > 0 {
            "is-warn"
        } else {
            "is-bad"
        };
        health.push_str(&health_chip(
            class,
            if cr_ok { "check" } else { "alert" },
            &format!("CR {cr_serving}/{cr_total} serving"),
        ));
    }
    if ec_total > 0 {
        let class = if !ec_ok {
            "is-bad"
        } else if ec_warn {
            "is-warn"
        } else {
            "is-ok"
        };
        health.push_str(&health_chip(
            class,
            if ec_ok && !ec_warn { "check" } else { "alert" },
            &format!("EC {ec_serving}/{ec_total} serving"),
        ));
    }
    let health_note = if ec_total > 0 && !ec_ok {
        format!(
            r#"<span class="xm-health-note is-bad">Below the {data}-fragment reconstruction threshold</span>"#,
            data = view.data_fragments,
        )
    } else if ec_total > 0 && ec_serving == view.data_fragments {
        format!(
            r#"<span class="xm-health-note is-warn">At the {data}-fragment read threshold &mdash; one more loss is unserviceable</span>"#,
            data = view.data_fragments,
        )
    } else if ec_total > 0 {
        format!(
            r#"<span class="xm-health-note">Reads need at least {data} of {ec_total} EC chains</span>"#,
            data = view.data_fragments,
        )
    } else {
        String::new()
    };

    // Group navigation, preserving the selected mapping.
    let (nav, group_note) = if view.num_groups <= 1 {
        (String::new(), String::new())
    } else {
        let prev_btn = match shown_group.checked_sub(1) {
            Some(prev) => format!(
                r#"<a class="xm-nav-btn" href="{}">&larr; Group {prev}</a>"#,
                components::html_escape(&detail_url(
                    cluster_prefix,
                    chain_id,
                    view.mapping_id,
                    Some(prev)
                )),
            ),
            None => r#"<span class="xm-nav-btn disabled">&larr; Group</span>"#.to_string(),
        };
        let next_btn = if shown_group + 1 < view.num_groups {
            let next = shown_group + 1;
            format!(
                r#"<a class="xm-nav-btn" href="{}">Group {next} &rarr;</a>"#,
                components::html_escape(&detail_url(
                    cluster_prefix,
                    chain_id,
                    view.mapping_id,
                    Some(next)
                )),
            )
        } else {
            r#"<span class="xm-nav-btn disabled">Group &rarr;</span>"#.to_string()
        };
        let group_note = if shown_group != view.own_group {
            format!(
                r#"<div class="xm-group-note">Viewing group <b>{shown_group}</b>; chain {chain_id} belongs to group <b>{own_group}</b>. <a class="id-link" href="{}">Jump back</a></div>"#,
                components::html_escape(&detail_url(
                    cluster_prefix,
                    chain_id,
                    view.mapping_id,
                    None
                )),
                own_group = view.own_group,
            )
        } else {
            String::new()
        };
        let nav = format!(
            r#"<div class="xm-nav">
  {prev_btn}
  <span class="xm-nav-pos">Group <b>{shown_group}</b> / {num_groups}</span>
  {next_btn}
</div>"#,
            num_groups = components::format_count(view.num_groups),
        );
        (nav, group_note)
    };

    let mapping_link = format!(
        r#"<a class="xm-map-link" href="{cluster_prefix}/ec-mappings/{mapping_id}">EC Mapping {mapping_id} &rarr;</a>"#,
        mapping_id = view.mapping_id,
    );

    format!(
        r#"<div class="detail-card xm-card" id="cr-ec-mapping">
  <h3>CR &harr; EC Mapping{mapping_link}</h3>
  {tabs}
  {facts}
  {flow}
  <div class="xm-foot">
    <div class="xm-health">{health}{health_note}</div>
    {nav}
  </div>
  {group_note}
</div>"#,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Two CR groups of three chains each, encoded as 2+1 into three EC chains
    /// per group: CR 100..=105 ↔ EC 200..=205.
    fn fixture() -> RoutingInfo {
        let json = r#"{
          "chains": {
            "100": {"chainId": 100, "chainVersion": 1, "targets": [{"targetId": 1001, "publicState": "SERVING"}]},
            "101": {"chainId": 101, "chainVersion": 1, "targets": [{"targetId": 1011, "publicState": "SERVING"}]},
            "102": {"chainId": 102, "chainVersion": 1, "targets": [{"targetId": 1021, "publicState": "SERVING"}]},
            "103": {"chainId": 103, "chainVersion": 1, "targets": [{"targetId": 1031, "publicState": "SERVING"}]},
            "104": {"chainId": 104, "chainVersion": 1, "targets": [{"targetId": 1041, "publicState": "SERVING"}]},
            "105": {"chainId": 105, "chainVersion": 1, "targets": [{"targetId": 1051, "publicState": "SERVING"}]},
            "200": {"chainId": 200, "chainVersion": 1, "targets": [{"targetId": 2001, "publicState": "SERVING"}]},
            "201": {"chainId": 201, "chainVersion": 1, "targets": [{"targetId": 2011, "publicState": "SERVING"}]},
            "202": {"chainId": 202, "chainVersion": 1, "targets": [{"targetId": 2021, "publicState": "SERVING"}]},
            "203": {"chainId": 203, "chainVersion": 1, "targets": [{"targetId": 2031, "publicState": "SERVING"}]},
            "204": {"chainId": 204, "chainVersion": 1, "targets": [{"targetId": 2041, "publicState": "SERVING"}]},
            "205": {"chainId": 205, "chainVersion": 1, "targets": [{"targetId": 2051, "publicState": "SERVING"}]}
          },
          "chainTables": {
            "1": {"1": {"chainTableId": 1, "chainTableVersion": 1, "chains": [100, 101, 102, 103, 104, 105], "desc": "cr"}},
            "2": {"1": {"chainTableId": 2, "chainTableVersion": 1, "chains": [200, 201, 202, 203, 204, 205], "desc": "ec"}}
          },
          "crEcMappings": {
            "7": {
              "crEcMappingId": 7,
              "crChainTableId": 1,
              "crChainTableVersion": 1,
              "ecChainTableId": 2,
              "ecChainTableVersion": 1,
              "crGroupSize": 3,
              "encodingArgs": {
                "encodingType": "ISA_L_RS_CAUCHY",
                "dataFragments": 2,
                "parityFragments": 1,
                "wordSize": 8
              }
            }
          }
        }"#;
        serde_json::from_str(json).expect("valid routing info fixture")
    }

    fn params(pairs: &[(&str, &str)]) -> HashMap<String, String> {
        pairs
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect()
    }

    #[test]
    fn resolves_group_from_cr_side() {
        let info = fixture();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let views = resolve(&info, 101);
        let _ = &health;
        assert_eq!(views.len(), 1);
        let view = &views[0];
        assert!(view.on_cr_side && !view.on_ec_side);
        assert_eq!(view.num_groups, 2);
        assert_eq!(view.ec_per_group, 3);
        assert_eq!(view.own_group, 0);

        let cr_slice = &view.cr_chains[..view.cr_group_size];
        assert_eq!(cr_slice, &[100, 101, 102]);
        assert_eq!(&view.ec_chains[..3], &[200, 201, 202]);
    }

    #[test]
    fn resolves_group_from_ec_side() {
        let info = fixture();
        let views = resolve(&info, 204);
        let view = &views[0];
        assert!(view.on_ec_side && !view.on_cr_side);
        assert_eq!(view.own_group, 1);
        assert_eq!(&view.ec_chains[3..6], &[203, 204, 205]);
    }

    #[test]
    fn renders_highlighted_group_with_health() {
        let info = fixture();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = render_section(&info, &health, 101, &params(&[]), "/c");
        // Only the group that contains chain 101 is rendered.
        assert!(html.contains(">101</a>"));
        assert!(html.contains(">102</a>"));
        assert!(html.contains(">200</a>"));
        assert!(html.contains(">202</a>"));
        assert!(!html.contains(">103</a>"));
        assert!(!html.contains(">203</a>"));
        // The viewed chain is marked current and the group health is shown.
        assert!(html.contains("this chain"));
        assert!(html.contains("is-current"));
        assert!(html.contains("D0") && html.contains("P0"));
        assert!(html.contains("CR 3/3 serving"));
        assert!(html.contains("EC 3/3 serving"));
        assert!(html.contains("Group <b>0</b> / 2"));
    }

    #[test]
    fn renders_requested_group_with_jump_back() {
        let info = fixture();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = render_section(&info, &health, 101, &params(&[("mg", "1")]), "/c");
        assert!(html.contains(">103</a>"));
        assert!(html.contains(">204</a>"));
        assert!(!html.contains("this chain"));
        assert!(html.contains("Viewing group <b>1</b>"));
        assert!(html.contains("Jump back"));
    }

    #[test]
    fn renders_critical_state_for_an_ec_group_at_the_threshold() {
        let mut info = fixture();
        // Group 1 (203/204/205) loses 205: 2/3 serving is exactly the read
        // threshold for data_fragments = 2.
        info.chains.remove("205");
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = render_section(&info, &health, 203, &params(&[]), "/c");
        assert!(html.contains(r#"<span class="badge orange">CRITICAL</span>"#));
        // EC lanes encode the member state in the dot tooltip, not a badge.
        assert!(html.contains("MISSING"));
        assert!(html.contains("2/3 serving"));
    }

    #[test]
    fn renders_unserviceable_state_for_an_ec_group_below_the_threshold() {
        let mut info = fixture();
        // Group 1 (203/204/205) loses 204 and 205: 1/3 serving is below the
        // data_fragments = 2 reconstruction threshold.
        info.chains.remove("204");
        info.chains.remove("205");
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = render_section(&info, &health, 203, &params(&[]), "/c");
        assert!(html.contains(r#"<span class="badge crimson">UNSERVICEABLE</span>"#));
    }

    #[test]
    fn skips_chains_outside_any_mapping() {
        let info = fixture();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        assert!(render_section(&info, &health, 999, &params(&[]), "/c").is_empty());
    }
}
