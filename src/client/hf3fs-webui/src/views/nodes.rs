use hf3fs_client::RoutingInfo;
use std::collections::{BTreeMap, HashMap, HashSet};

use crate::components::{self, LayoutContext};
use crate::state::{GcNodeDiskStatus, StorageNodeChunkEngineUsage, StorageNodeSpaceInfo};

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

/// Disk indexes with the chunk-engine disk-error flag, grouped by node.
fn damaged_disks_by_node(
    usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
) -> HashMap<u32, HashSet<u32>> {
    usage
        .iter()
        .map(|(&node_id, ce)| {
            (
                node_id,
                ce.disks
                    .iter()
                    .filter(|disk| disk.disk_error)
                    .map(|disk| disk.disk_index)
                    .collect::<HashSet<_>>(),
            )
        })
        .filter(|(_, disks)| !disks.is_empty())
        .collect()
}

/// Link from a node's disk-status count to the Disks table filtered by that
/// node and status.
fn disk_status_href(cluster_prefix: &str, node_id: u32, state: &str) -> String {
    if state == "OK" {
        format!("{cluster_prefix}/storages?f_node_id={node_id}")
    } else {
        format!("{cluster_prefix}/storages?f_node_id={node_id}&amp;fe_local_status={state}")
    }
}

/// Local Status cell: exclusive counts of the node's abnormal disks, each
/// linking to the matching filtered Disks table.
fn local_status_counts_html(
    node: &hf3fs_client::NodeInfo,
    node_id: u32,
    cluster_prefix: &str,
    counts: crate::chain_health::DiskStatusCounts,
) -> String {
    if node.node_type != hf3fs_client::NodeType::Storage {
        return r#"<span class="muted">—</span>"#.to_string();
    }
    let mut badges = String::new();
    for (state, count) in [
        ("DAMAGED", counts.damaged),
        ("OFFLINE", counts.offline),
        ("CRITICAL", counts.critical),
        ("SYNCING", counts.syncing),
    ] {
        if count == 0 {
            continue;
        }
        if !badges.is_empty() {
            badges.push(' ');
        }
        let color = components::status_color(state);
        let href = disk_status_href(cluster_prefix, node_id, state);
        badges.push_str(&format!(
            r#"<a href="{href}" class="badge {color}" title="{state} disks on this node">{state} {count}</a>"#,
        ));
    }
    if badges.is_empty() {
        let href = disk_status_href(cluster_prefix, node_id, "OK");
        format!(r#"<a href="{href}" class="badge green" title="All disks of this node">OK</a>"#)
    } else {
        badges
    }
}

/// Used share of the disks reported by the node's last `spaceInfo` sample.
fn node_usage_pct(space_info: Option<&StorageNodeSpaceInfo>) -> Option<f64> {
    let space_info = space_info?;
    let capacity: u64 = space_info.disks.iter().map(|disk| disk.capacity).sum();
    let free: u64 = space_info.disks.iter().map(|disk| disk.free).sum();
    (capacity > 0).then(|| capacity.saturating_sub(free) as f64 / capacity as f64 * 100.0)
}

/// Severity order of a node's abnormal disk counts (worst disk state first).
fn node_disk_status_order(counts: crate::chain_health::DiskStatusCounts) -> u8 {
    if counts.damaged > 0 {
        3
    } else if counts.offline > 0 {
        4
    } else if counts.critical > 0 {
        5
    } else if counts.syncing > 0 {
        6
    } else {
        9 // OK
    }
}

pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    params: &HashMap<String, String>,
) -> String {
    // Optional status filter: ?fe_status=HEARTBEAT_FAILED etc.
    let fe_status = params.get("fe_status").map(|s| s.as_str());
    // ?only_critical=1 — only nodes whose local status is CRITICAL (they carry
    // a critical target: the last SERVING replica of a multi-target chain, or a
    // SERVING target of a CRITICAL/UNSERVICEABLE chain). Deliberately not
    // `fe_local_status`: table.js treats `fe_<column>` as its own enum-filter
    // parameter.
    let only_critical = params
        .get("only_critical")
        .is_some_and(|v| v == "1" || v.eq_ignore_ascii_case("true"));

    // Collect all nodes; sort by node_id for stable initial order.
    let mut nodes: Vec<(u32, &hf3fs_client::NodeInfo)> = info
        .nodes
        .iter()
        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v))
        .filter(|(id, node)| {
            (!only_critical || health.is_critical_node(*id))
                && fe_status
                    .map(|s| components::node_status_str(&node.status) == s)
                    .unwrap_or(true)
        })
        .collect();
    nodes.sort_by_key(|(id, _)| *id);

    // Exclusive abnormal-disk counts drive the count-style Local Status cell.
    let damaged = damaged_disks_by_node(chunk_engine_usage);
    let disk_counts = health.disk_status_counts_by_node(&damaged);

    // Build JSON rows — emit raw primitive values only; the JS engine
    // renders links and badges client-side using cluster_prefix.
    let mut rows_json = String::from("[");
    let mut version_counts = BTreeMap::new();
    for (i, (node_id, node)) in nodes.iter().enumerate() {
        let status_str = components::node_status_str(&node.status);
        let local_status = health.node_local_status(*node_id);
        let counts = disk_counts.get(node_id).copied().unwrap_or_default();
        let local_status_html = js_str(&local_status_counts_html(
            node,
            *node_id,
            ctx.cluster_prefix,
            counts,
        ));
        let usage_pct = node_usage_pct(space_info.get(node_id))
            .map(|pct| format!("{pct:.1}"))
            .unwrap_or_else(|| "null".to_string());
        let type_str = components::node_type_str(&node.node_type);
        let config_str = components::config_status_str(&node.config_status);
        let hostname = js_str(&node.app.hostname);
        let heartbeat = js_str(&components::format_timestamp_or(
            &node.last_heartbeat_ts,
            "Never",
        ));
        let cfg_ver = node.config_version;
        let release_version = components::format_release_version(&node.app.release_version);
        let release_ver = js_str(&release_version);
        *version_counts
            .entry((type_str, status_str, release_version))
            .or_insert(0usize) += 1;
        // Lower order = shown first. Anomalous states sort before healthy ones:
        // heartbeat failures first, then the worst abnormal disk state.
        let status_order: u8 = match status_str {
            "HEARTBEAT_FAILED" => 0,
            "HEARTBEAT_CONNECTING" => 1,
            "DISABLED" => 2,
            _ => node_disk_status_order(counts),
        };
        if i > 0 {
            rows_json.push(',');
        }
        rows_json.push_str(&format!(
            concat!(
                r#"{{"#,
                r#""node_id":{node_id},"#,
                r#""hostname":"{hostname}","#,
                r#""type":"{type_str}","#,
                r#""status":"{status_str}","#,
                r#""local_status":"{local_status}","#,
                r#""local_status_html":"{local_status_html}","#,
                r#""usage_pct":{usage_pct},"#,
                r#""status_order":{status_order},"#,
                r#""heartbeat":"{heartbeat}","#,
                r#""config_ver":{cfg_ver},"#,
                r#""config_status":"{config_str}","#,
                r#""release_ver":"{release_ver}""#,
                r#"}}"#
            ),
            node_id = node_id,
            hostname = hostname,
            type_str = type_str,
            status_str = status_str,
            local_status = local_status,
            local_status_html = local_status_html,
            usage_pct = usage_pct,
            status_order = status_order,
            heartbeat = heartbeat,
            cfg_ver = cfg_ver,
            config_str = config_str,
            release_ver = release_ver,
        ));
    }
    rows_json.push(']');

    // Column definitions for the client-side engine.
    // "link" columns render as <a href> using cluster_prefix + entity + raw id.
    // "enum" columns render a colored badge automatically.
    let columns_json = concat!(
        r#"["#,
        r#"{"key":"node_id","label":"Node ID","type":"link","entity":"nodes"},"#,
        r#"{"key":"hostname","label":"Hostname","type":"hostnodelink","truncate":165},"#,
        r#"{"key":"type","label":"Type","type":"enum","values":["MGMTD","META","STORAGE","CLIENT","FUSE","EC_WORKER","GC_WORKER","KVCACHE","VECACHE","META_CACHE_DIRECTORY"]},"#,
        r#"{"key":"status","label":"Status","type":"enum","values":["PRIMARY_MGMTD","HEARTBEAT_CONNECTED","HEARTBEAT_CONNECTING","HEARTBEAT_FAILED","DISABLED"]},"#,
        r#"{"key":"local_status_html","label":"Local Status","type":"html"},"#,
        r#"{"key":"usage_pct","label":"Usage","type":"bar"},"#,
        r#"{"key":"local_status","label":"","type":"enum","values":["OK","SYNCING","CRITICAL"],"hidden":true},"#,
        r#"{"key":"heartbeat","label":"Last Heartbeat","type":"text","style":"white-space:nowrap","truncate":150},"#,
        r#"{"key":"config_ver","label":"Config Ver","type":"id"},"#,
        r#"{"key":"config_status","label":"Config Status","type":"enum","values":["NORMAL","DIRTY","FAILED","UNKNOWN","STALE"]},"#,
        r#"{"key":"release_ver","label":"Release Version","type":"text","style":"white-space:nowrap","truncate":150},"#,
        r#"{"key":"status_order","label":"","type":"id","hidden":true}"#,
        r#"]"#
    );

    let cluster_prefix = js_str(ctx.cluster_prefix);

    let version_rows: Vec<_> = version_counts
        .into_iter()
        .map(|((node_type, status, release_version), count)| {
            serde_json::json!({
                "version_type": node_type,
                "version_status": status,
                "version_release": release_version,
                "version_count": count,
            })
        })
        .collect();
    // Use distinct column keys so the two tables' URL filters stay independent.
    let version_config = serde_json::json!({
        "columns": [
            {"key": "version_type", "label": "Type", "type": "enum", "values": ["MGMTD", "META", "STORAGE", "CLIENT", "FUSE", "EC_WORKER", "GC_WORKER", "KVCACHE", "VECACHE","META_CACHE_DIRECTORY"]},
            {"key": "version_status", "label": "Status", "type": "enum", "values": ["PRIMARY_MGMTD", "HEARTBEAT_CONNECTED", "HEARTBEAT_CONNECTING", "HEARTBEAT_FAILED", "DISABLED"]},
            {"key": "version_release", "label": "Release Version", "type": "text", "style": "white-space:nowrap"},
            {"key": "version_count", "label": "Count", "type": "id"},
        ],
        "rows": version_rows,
        "table_id": "node_versions",
    });
    let version_config = components::html_escape(&version_config.to_string());

    let content = format!(
        r#"<script>window.__CT_TABLE__={{"columns":{columns_json},"rows":{rows_json},"cluster_prefix":"{cluster_prefix}","defaultSort":"status_order","defaultSortDir":"asc","compact":true}};</script>
<div id="ct-root">
<table>
<thead><tr></tr></thead>
<tbody></tbody>
</table>
<div class="ct-footer"></div>
</div>
<h3 style="margin-top:24px">Version Summary</h3>
<div id="ct-node-versions" class="ct-root" data-ct-config="{version_config}">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>"#,
    );

    components::layout(ctx, &content)
}

pub fn detail_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    id: &str,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    gc_disk_status: &HashMap<u32, GcNodeDiskStatus>,
    gc_chain_index: &HashMap<u32, hf3fs_client::GcChainSummary>,
    qos_config: Option<&crate::qos_config::QosConfigSnapshot>,
) -> String {
    let node_id: u32 = id.parse().unwrap_or(0);

    let node = match info.nodes.get(id) {
        Some(n) => n,
        None => return components::not_found_page(ctx, "Node", id),
    };

    let status_str = components::node_status_str(&node.status);
    let type_str = components::node_type_str(&node.node_type);
    let config_str = components::config_status_str(&node.config_status);
    let release_str = components::format_release_version(&node.app.release_version);

    let escaped_hostname = components::html_escape(&node.app.hostname);
    let hostname_link = format!(
        r#"<a href="{}/nodes?f_hostname={}" class="id-link">{escaped_hostname}</a>"#,
        ctx.cluster_prefix,
        components::url_encode(&node.app.hostname),
    );
    let badge_status = components::status_badge(status_str);
    let local_status_badge = components::status_badge(health.node_local_status(node_id));
    let escaped_heartbeat = components::format_timestamp_or(&node.last_heartbeat_ts, "Never");
    let pid = node.app.pid;
    let cfg_ver = node.config_version;
    let badge_config = components::status_badge(config_str);
    let escaped_release = components::html_escape(&release_str);

    // Collect endpoints from non-Core service groups.
    let endpoints_str = {
        let eps: Vec<String> = node
            .app
            .service_groups
            .iter()
            .filter(|sg| !sg.services.iter().any(|s| s == "Core"))
            .flat_map(|sg| sg.endpoints.iter())
            .map(|e| components::html_escape(e))
            .collect();
        if eps.is_empty() {
            String::new()
        } else {
            eps.join(", ")
        }
    };
    let endpoints_row = if endpoints_str.is_empty() {
        String::new()
    } else {
        format!(
            r#"<div class="detail-row"><div class="label">Endpoints</div><div class="value" style="font-size:12px">{endpoints_str}</div></div>"#
        )
    };

    // Node info card.
    let info_card = format!(
        r#"<div class="detail-card">
  <h3>Node Info</h3>
  <div class="detail-row"><div class="label">Node ID</div><div class="value">{node_id}</div></div>
  <div class="detail-row"><div class="label">Hostname</div><div class="value">{hostname_link}</div></div>
  <div class="detail-row"><div class="label">Type</div><div class="value">{type_str}</div></div>
  <div class="detail-row"><div class="label">Status</div><div class="value">{badge_status}</div></div>
  <div class="detail-row"><div class="label">Local Status</div><div class="value">{local_status_badge}</div></div>
  <div class="detail-row"><div class="label">Last Heartbeat</div><div class="value">{escaped_heartbeat}</div></div>
  <div class="detail-row"><div class="label">PID</div><div class="value">{pid}</div></div>
  <div class="detail-row"><div class="label">Config Version</div><div class="value">{cfg_ver}</div></div>
  <div class="detail-row"><div class="label">Config Status</div><div class="value">{badge_config}</div></div>
  <div class="detail-row"><div class="label">Release Version</div><div class="value">{escaped_release}</div></div>
  {endpoints_row}
</div>"#,
    );

    let back_url = format!("{}/nodes", ctx.cluster_prefix);

    // Extra card (placed in the detail-grid next to info) and optional
    // full-width section below, depending on node type.
    let (extra_card, extra_section) = match node.node_type {
        hf3fs_client::NodeType::Storage => (
            String::new(),
            crate::views::storages::disk_section(
                ctx,
                health,
                node_id,
                space_info,
                chunk_engine_usage,
                qos_config,
            ),
        ),
        hf3fs_client::NodeType::GcWorker => {
            let (summary, disk_table, active_chains, errors_table) =
                crate::views::gc::gc_node_disk_section(
                    ctx,
                    node_id,
                    gc_disk_status,
                    gc_chain_index,
                    space_info,
                );
            (
                summary,
                format!("{active_chains}{errors_table}{disk_table}"),
            )
        }
        _ => (String::new(), String::new()),
    };

    let content = format!(
        r#"<div class="header">
  <h1>Node {node_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to Nodes</a></div>
</div>
<div class="detail-grid" style="grid-template-columns: 1fr 1fr">
  {info_card}
  {extra_card}
</div>
{extra_section}"#,
    );

    components::layout(ctx, &content)
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{ChainInfo, ChainTargetInfo, PublicTargetState, TargetInfo};

    /// Node 2 carries the only serving target of a CRITICAL chain, node 3 has
    /// a syncing target, node 1 has a damaged disk, node 4 is healthy.
    fn sample_info() -> RoutingInfo {
        let mut info = RoutingInfo::default();
        for id in [1u32, 2, 3, 4] {
            info.nodes.insert(
                id.to_string(),
                hf3fs_client::NodeInfo {
                    node_type: hf3fs_client::NodeType::Storage,
                    status: hf3fs_client::NodeStatus::HeartbeatConnected,
                    ..Default::default()
                },
            );
        }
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
        // Two serving copies and one syncing replica: the chain is SYNCING and
        // none of its nodes is critical, but node 3 has a syncing target.
        info.chains.insert(
            "101".to_string(),
            ChainInfo {
                chain_id: 101,
                targets: vec![
                    ChainTargetInfo {
                        target_id: 1011,
                        public_state: PublicTargetState::Serving,
                    },
                    ChainTargetInfo {
                        target_id: 1012,
                        public_state: PublicTargetState::Serving,
                    },
                    ChainTargetInfo {
                        target_id: 1013,
                        public_state: PublicTargetState::Syncing,
                    },
                ],
                ..Default::default()
            },
        );
        for (target_id, chain_id, node_id, disk_index) in [
            (1001u64, 100u32, 2u32, 0u32),
            (1002, 100, 2, 1),
            (1011, 101, 4, 0),
            (1012, 101, 5, 0),
            (1013, 101, 3, 0),
        ] {
            info.targets.insert(
                target_id.to_string(),
                TargetInfo {
                    target_id,
                    chain_id,
                    node_id: Some(node_id),
                    disk_index: Some(disk_index),
                    ..Default::default()
                },
            );
        }
        info
    }

    fn layout_context() -> LayoutContext<'static> {
        LayoutContext {
            title: "Nodes",
            active_page: "nodes",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/nodes",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        }
    }

    fn space(disks: Vec<(u64, u64)>) -> StorageNodeSpaceInfo {
        StorageNodeSpaceInfo {
            disks: disks
                .into_iter()
                .enumerate()
                .map(|(index, (capacity, free))| hf3fs_client::SpaceInfo {
                    path: format!("/data/disk{index}"),
                    capacity,
                    free,
                    ..Default::default()
                })
                .collect(),
            fetched_at: "now".into(),
            last_error: None,
        }
    }

    #[test]
    fn local_status_column_counts_disks_and_adds_usage() {
        let info = sample_info();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let space_info = HashMap::from([
            (1u32, space(vec![(100, 50)])),
            (2u32, space(vec![(100, 20)])),
            (3u32, space(vec![(100, 90)])),
            (4u32, space(vec![(100, 50)])),
        ]);
        // Node 1's only disk is flagged as damaged by the chunk engine.
        let ce_usage = HashMap::from([(
            1u32,
            StorageNodeChunkEngineUsage {
                disks: vec![hf3fs_client::ChunkEngineUsagePerDisk {
                    disk_index: 0,
                    disk_path: "/data/disk0".into(),
                    disk_error: true,
                    ..Default::default()
                }],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let html = list_page(
            &layout_context(),
            &info,
            &health,
            &space_info,
            &ce_usage,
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

        let columns = table["columns"].as_array().expect("columns");
        let status_column = columns
            .iter()
            .find(|column| column["key"] == "local_status_html")
            .expect("local status column");
        assert_eq!(status_column["label"], "Local Status");
        assert_eq!(status_column["type"], "html");
        assert!(columns
            .iter()
            .any(|column| column["key"] == "usage_pct" && column["type"] == "bar"));
        // The enum stays available (hidden) for the ?fe_local_status filter.
        assert!(columns
            .iter()
            .any(|column| column["key"] == "local_status" && column["hidden"] == true));

        let rows: Vec<(u64, &str, &str, u64)> = table["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .map(|row| {
                (
                    row["node_id"].as_u64().expect("node id"),
                    row["local_status_html"].as_str().expect("counts"),
                    row["local_status"].as_str().expect("local status"),
                    row["status_order"].as_u64().expect("status order"),
                )
            })
            .collect();
        assert_eq!(
            rows.iter().map(|row| row.0).collect::<Vec<_>>(),
            vec![1, 2, 3, 4]
        );
        // Count-style cells: each count links to the Disks table filtered by
        // node and status (exclusive disk counts, DAMAGED first).
        assert!(rows[0]
            .1
            .contains("f_node_id=1&amp;fe_local_status=DAMAGED"));
        assert!(rows[0].1.contains(">DAMAGED 1</a>"));
        // Node 2 has one critical disk and one disk whose only target is offline.
        assert!(rows[1]
            .1
            .contains("f_node_id=2&amp;fe_local_status=CRITICAL"));
        assert!(rows[1].1.contains(">CRITICAL 1</a>"));
        assert!(rows[1]
            .1
            .contains("f_node_id=2&amp;fe_local_status=OFFLINE"));
        assert!(rows[1].1.contains(">OFFLINE 1</a>"));
        assert!(rows[2]
            .1
            .contains("f_node_id=3&amp;fe_local_status=SYNCING"));
        assert!(rows[2].1.contains(">SYNCING 1</a>"));
        assert!(rows[3]
            .1
            .contains(r#"<a href="/test/storages?f_node_id=4""#));
        assert!(rows[3].1.contains(">OK</a>"));
        // The hidden enum keeps the node-level state for table filters.
        assert_eq!(rows[0].2, "OK");
        assert_eq!(rows[1].2, "CRITICAL");
        assert_eq!(rows[2].2, "SYNCING");
        // Sorting: damaged first, then critical, syncing and OK.
        let orders: Vec<u64> = rows.iter().map(|row| row.3).collect();
        assert_eq!(orders, vec![3, 4, 6, 9]);
        // Usage is the used share of the node's reported disks.
        let usage: Vec<f64> = table["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .map(|row| row["usage_pct"].as_f64().expect("usage"))
            .collect();
        assert_eq!(usage, vec![50.0, 80.0, 10.0, 50.0]);
    }
}
