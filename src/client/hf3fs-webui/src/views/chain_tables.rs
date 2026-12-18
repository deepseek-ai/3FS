use hf3fs_client::RoutingInfo;
use std::collections::HashMap;
use std::collections::HashSet;

use crate::components::{self, LayoutContext};

/// Sum of `usedSize` over the distinct targets of the given chains.
///
/// Targets are deduplicated so one physical target is never counted twice,
/// even if the same chain appears in multiple chain tables.
fn sum_chain_targets_used_size(
    info: &RoutingInfo,
    chain_ids: impl IntoIterator<Item = u32>,
) -> u64 {
    let mut target_ids: HashSet<u64> = HashSet::new();
    for chain_id in chain_ids {
        let Some(chain) = info.chains.get(&chain_id.to_string()) else {
            continue;
        };
        target_ids.extend(chain.targets.iter().map(|target| target.target_id));
    }
    target_ids
        .into_iter()
        .filter_map(|target_id| info.targets.get(&target_id.to_string()))
        .map(|target| target.used_size)
        .sum()
}

/// Chain-level CR/EC classification, derived from the latest versions of the
/// chain tables referenced by the CR/EC mappings.
fn cr_ec_chain_sets(info: &RoutingInfo) -> (HashSet<u32>, HashSet<u32>) {
    let mut cr_chains = HashSet::new();
    let mut ec_chains = HashSet::new();
    for mapping in info.cr_ec_mappings.values() {
        if let Some(ct) = info
            .chain_tables
            .get(&mapping.cr_chain_table_id.to_string())
            .and_then(|versions| components::get_latest_chain_table(versions))
        {
            cr_chains.extend(ct.chains.iter().copied());
        }
        if let Some(ct) = info
            .chain_tables
            .get(&mapping.ec_chain_table_id.to_string())
            .and_then(|versions| components::get_latest_chain_table(versions))
        {
            ec_chains.extend(ct.chains.iter().copied());
        }
    }
    (cr_chains, ec_chains)
}

struct ChainTypeUsedSize {
    label: &'static str,
    badge: &'static str,
    chain_count: usize,
    used_size: u64,
}

/// Total target used size grouped by chain type. The groups are mutually
/// exclusive: CR-only, EC-only, CR+EC, and everything else.
fn chain_type_used_sizes(info: &RoutingInfo) -> Vec<ChainTypeUsedSize> {
    let (cr_chains, ec_chains) = cr_ec_chain_sets(info);

    let mut all_chain_ids: Vec<u32> = info
        .chains
        .keys()
        .filter_map(|id| id.parse::<u32>().ok())
        .collect();
    all_chain_ids.sort_unstable();

    let cr_only: Vec<u32> = all_chain_ids
        .iter()
        .copied()
        .filter(|id| cr_chains.contains(id) && !ec_chains.contains(id))
        .collect();
    let ec_only: Vec<u32> = all_chain_ids
        .iter()
        .copied()
        .filter(|id| ec_chains.contains(id) && !cr_chains.contains(id))
        .collect();
    let cr_ec: Vec<u32> = all_chain_ids
        .iter()
        .copied()
        .filter(|id| cr_chains.contains(id) && ec_chains.contains(id))
        .collect();
    let other: Vec<u32> = all_chain_ids
        .iter()
        .copied()
        .filter(|id| !cr_chains.contains(id) && !ec_chains.contains(id))
        .collect();

    let group = |label: &'static str, badge: &'static str, chains: Vec<u32>| {
        let used_size = sum_chain_targets_used_size(info, chains.iter().copied());
        ChainTypeUsedSize {
            label,
            badge,
            chain_count: chains.len(),
            used_size,
        }
    };

    vec![
        group("CR", "green", cr_only),
        group("EC", "yellow", ec_only),
        group("CR+EC", "yellow", cr_ec),
        group("Other", "gray", other),
    ]
}

pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    params: &HashMap<String, String>,
) -> String {
    let base_url = format!("{}/chain-tables", ctx.cluster_prefix);
    let current_path = components::full_query_path(&base_url, params);

    // Build sets of CR and EC chain table IDs from ec_mappings.
    let mut cr_ct_ids: HashSet<u32> = HashSet::new();
    let mut ec_ct_ids: HashSet<u32> = HashSet::new();
    for m in info.cr_ec_mappings.values() {
        cr_ct_ids.insert(m.cr_chain_table_id);
        ec_ct_ids.insert(m.ec_chain_table_id);
    }

    // Collect chain tables: for each ID, show the latest version.
    let mut table_entries: Vec<(u32, &hf3fs_client::ChainTable)> = Vec::new();
    for (id_str, versions) in &info.chain_tables {
        let id = id_str.parse::<u32>().unwrap_or(0);
        if let Some(latest) = components::get_latest_chain_table(versions) {
            table_entries.push((id, latest));
        }
    }
    table_entries.sort_by_key(|(id, _)| *id);

    let total = table_entries.len();

    let mut rows = String::new();
    for (ct_id, ct) in &table_entries {
        let num_chains = ct.chains.len();
        let escaped_desc = if ct.desc.is_empty() {
            r#"<span class="muted">—</span>"#.to_string()
        } else {
            components::html_escape(&ct.desc)
        };
        let ct_version = ct.chain_table_version;
        let used_size = sum_chain_targets_used_size(info, ct.chains.iter().copied());
        let used_size_str = components::format_bytes(used_size);

        // Determine CR/EC type based on ec_mappings
        let type_badge = if cr_ct_ids.contains(ct_id) && ec_ct_ids.contains(ct_id) {
            r#"<span class="badge yellow">CR+EC</span>"#.to_string()
        } else if cr_ct_ids.contains(ct_id) {
            r#"<span class="badge green">CR</span>"#.to_string()
        } else if ec_ct_ids.contains(ct_id) {
            r#"<span class="badge yellow">EC</span>"#.to_string()
        } else {
            r#"<span class="badge gray">-</span>"#.to_string()
        };

        // Both the chain table ID and the chain count link to chains filtered by this chain table.
        let chains_url = format!("{}/chains?ct_id={}", ctx.cluster_prefix, ct_id);
        let ct_id_link = format!(r#"<a href="{chains_url}" class="id-link">{ct_id}</a>"#);
        let chains_link = format!(r#"<a href="{chains_url}" class="id-link">{num_chains}</a>"#);

        rows.push_str(&format!(
            r#"<tr>
  <td>{ct_id_link}</td>
  <td>{ct_version}</td>
  <td>{chains_link}</td>
  <td title="{used_size} bytes">{used_size_str}</td>
  <td>{type_badge}</td>
  <td>{escaped_desc}</td>
</tr>"#,
        ));
    }

    // Summary of target used size by chain type.
    let type_sizes = chain_type_used_sizes(info);
    let mut summary_rows = String::new();
    for group in &type_sizes {
        let used_size_str = components::format_bytes(group.used_size);
        summary_rows.push_str(&format!(
            r#"<tr>
  <td><span class="badge {badge}">{label}</span></td>
  <td>{chain_count}</td>
  <td title="{used_size} bytes">{used_size_str}</td>
</tr>"#,
            badge = group.badge,
            label = group.label,
            chain_count = group.chain_count,
            used_size = group.used_size,
        ));
    }
    let total_chains = info
        .chains
        .keys()
        .filter_map(|id| id.parse::<u32>().ok())
        .count();
    let total_used_size = sum_chain_targets_used_size(
        info,
        info.chains.keys().filter_map(|id| id.parse::<u32>().ok()),
    );
    let total_used_size_str = components::format_bytes(total_used_size);
    summary_rows.push_str(&format!(
        r#"<tr style="font-weight:600;border-top:2px solid #e2e8f0">
  <td>Total</td>
  <td>{total_chains}</td>
  <td title="{total_used_size} bytes">{total_used_size_str}</td>
</tr>"#,
    ));

    let content = format!(
        r#"<div class="count-info">{total} chain tables</div>
<table>
<thead><tr>
  <th>Chain Table ID</th><th>Latest Version</th><th>Num Chains</th><th>Total Target Used Size</th><th>Type</th><th>Description</th>
</tr></thead>
<tbody>{rows}</tbody>
</table>
<div class="section-header" style="margin-top:24px">
  <h3>Target Used Size by Chain Type</h3>
</div>
<table>
<thead><tr>
  <th>Chain Type</th><th>Num Chains</th><th>Total Target Used Size</th>
</tr></thead>
<tbody>{summary_rows}</tbody>
</table>"#,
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
    use hf3fs_client::{ChainInfo, ChainTable, ChainTargetInfo, CrEcMappingInfo, TargetInfo};

    fn sample_info() -> RoutingInfo {
        let chain = |id: u32, target_ids: &[u64]| {
            (
                id.to_string(),
                ChainInfo {
                    chain_id: id,
                    targets: target_ids
                        .iter()
                        .map(|target_id| ChainTargetInfo {
                            target_id: *target_id,
                            ..Default::default()
                        })
                        .collect(),
                    ..Default::default()
                },
            )
        };
        let chains = HashMap::from([
            chain(1, &[1, 2]),
            chain(2, &[3]),
            chain(3, &[4]),
            chain(4, &[5]),
            // Duplicate target and a missing target must not distort the sum.
            chain(5, &[6, 6, 7]),
        ]);

        let target = |id: u64, used_size: u64| {
            (
                id.to_string(),
                TargetInfo {
                    target_id: id,
                    used_size,
                    ..Default::default()
                },
            )
        };
        let targets = HashMap::from([
            target(1, 100),
            target(2, 200),
            target(3, 300),
            target(4, 400),
            target(5, 500),
            target(6, 600),
        ]);

        let chain_table = |id: u32, version: u32, chain_ids: &[u32]| ChainTable {
            chain_table_id: id,
            chain_table_version: version,
            chains: chain_ids.to_vec(),
            ..Default::default()
        };
        let mut ct10_versions = HashMap::new();
        // Older versions must be ignored.
        ct10_versions.insert("1".to_string(), chain_table(10, 1, &[99]));
        ct10_versions.insert("2".to_string(), chain_table(10, 2, &[1, 3, 5]));
        let chain_tables = HashMap::from([
            ("10".to_string(), ct10_versions),
            (
                "20".to_string(),
                HashMap::from([("1".to_string(), chain_table(20, 1, &[2, 3]))]),
            ),
            (
                "30".to_string(),
                HashMap::from([("1".to_string(), chain_table(30, 1, &[4]))]),
            ),
        ]);

        let mappings = HashMap::from([(
            "0".to_string(),
            CrEcMappingInfo {
                cr_ec_mapping_id: 0,
                cr_chain_table_id: 10,
                cr_chain_table_version: 2,
                ec_chain_table_id: 20,
                ec_chain_table_version: 1,
                ..Default::default()
            },
        )]);

        RoutingInfo {
            chains,
            targets,
            chain_tables,
            cr_ec_mappings: mappings,
            ..Default::default()
        }
    }

    fn layout_context() -> LayoutContext<'static> {
        LayoutContext {
            title: "Chain Tables",
            active_page: "chain_tables",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/chain-tables",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        }
    }

    #[test]
    fn chain_table_used_size_uses_latest_version_and_distinct_targets() {
        let info = sample_info();
        let mut entries: Vec<(u32, &ChainTable)> = info
            .chain_tables
            .iter()
            .filter_map(|(id, versions)| {
                Some((
                    id.parse::<u32>().ok()?,
                    components::get_latest_chain_table(versions)?,
                ))
            })
            .collect();
        entries.sort_by_key(|(id, _)| *id);

        let sizes: Vec<(u32, u64)> = entries
            .iter()
            .map(|(id, ct)| {
                (
                    *id,
                    sum_chain_targets_used_size(&info, ct.chains.iter().copied()),
                )
            })
            .collect();
        assert_eq!(sizes, vec![(10, 1300), (20, 700), (30, 500)]);
    }

    #[test]
    fn chain_type_groups_are_disjoint_and_cover_all_chains() {
        let info = sample_info();
        let groups = chain_type_used_sizes(&info);
        let summary: Vec<(&str, usize, u64)> = groups
            .iter()
            .map(|g| (g.label, g.chain_count, g.used_size))
            .collect();
        assert_eq!(
            summary,
            vec![
                ("CR", 2, 900),
                ("EC", 1, 300),
                ("CR+EC", 1, 400),
                ("Other", 1, 500),
            ]
        );
        assert_eq!(
            summary.iter().map(|(_, count, _)| count).sum::<usize>(),
            info.chains.len()
        );
        assert_eq!(
            summary.iter().map(|(_, _, size)| size).sum::<u64>(),
            sum_chain_targets_used_size(
                &info,
                info.chains.keys().filter_map(|id| id.parse::<u32>().ok())
            )
        );
    }

    #[test]
    fn page_renders_per_table_and_type_summary_sizes() {
        let html = list_page(&layout_context(), &sample_info(), &HashMap::new());

        assert!(html.contains("<th>Num Chains</th><th>Total Target Used Size</th>"));
        assert!(html.contains("<h3>Target Used Size by Chain Type</h3>"));
        assert!(html.contains(r#"title="1300 bytes">1.27 KiB</td>"#));
        assert!(html.contains(r#"title="700 bytes">700 B</td>"#));
        assert!(html.contains(r#"title="500 bytes">500 B</td>"#));
        assert!(html.contains(r#"title="900 bytes">900 B</td>"#));
        assert!(html.contains(r#"title="2100 bytes">2.05 KiB</td>"#));
    }
}
