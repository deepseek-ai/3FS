use hf3fs_client::{DiskMediaType, RoutingInfo};
use std::collections::HashMap;

use crate::components::{self, LayoutContext};
use crate::qos_config::QosConfigSnapshot;
use crate::state::{StorageNodeChunkEngineUsage, StorageNodeSpaceInfo};

fn disk_error_status(disk: &hf3fs_client::ChunkEngineUsagePerDisk) -> &'static str {
    if disk.disk_error {
        "IO_FAILED"
    } else {
        "NO_ERROR_REPORTED"
    }
}

/// Severity order of the merged disk status, most urgent first.
fn disk_status_order(status: &str) -> u8 {
    match status {
        "DAMAGED" => 0,
        "OFFLINE" => 1,
        "CRITICAL" => 2,
        "SYNCING" => 3,
        _ => 4, // OK
    }
}

/// Badges for the distinct QoS disk rule indexes matched by a set of disks.
fn qos_rule_badges(
    qos_config: Option<&QosConfigSnapshot>,
    indices: impl IntoIterator<Item = Option<u32>>,
) -> String {
    let mut seen = std::collections::BTreeSet::new();
    let mut badges = Vec::new();
    let mut has_none = false;
    for index in indices {
        match index {
            Some(index) => {
                if seen.insert(index) {
                    badges.push(components::qos_rule_badge(qos_config, Some(index)));
                }
            }
            None => has_none = true,
        }
    }
    if badges.is_empty() {
        components::qos_rule_badge(qos_config, None)
    } else {
        if has_none {
            badges.push(
                r#"<span class="muted" title="Some disks matched no QoS rule">—</span>"#
                    .to_string(),
            );
        }
        badges.join(" ")
    }
}

/// QoS disk rules reference section for the Disks page.
fn qos_rules_section(qos_config: Option<&QosConfigSnapshot>) -> String {
    let Some(snapshot) = qos_config else {
        return String::new();
    };
    if snapshot.rules.is_empty() {
        return String::new();
    }
    let mut rows = String::new();
    for (index, rule) in snapshot.rules.iter().enumerate() {
        let read = rule.read_budget().unwrap_or_else(|| "—".to_string());
        let write = rule.write_budget().unwrap_or_else(|| "—".to_string());
        let share = if rule.share_read_write_bucket {
            "yes"
        } else {
            "no"
        };
        rows.push_str(&format!(
            r#"<tr>
  <td>#{index}</td>
  <td>{}</td>
  <td>{}</td>
  <td>{}</td>
  <td>{share}</td>
</tr>"#,
            components::html_escape(&rule.match_summary()),
            components::html_escape(&read),
            components::html_escape(&write),
        ));
    }
    let count = snapshot.rules.len();
    let version = snapshot.config_version;
    format!(
        r#"<div class="detail-card" id="qos-disk-rules" style="grid-column: 1 / -1; margin-top: 24px">
  <h3>QoS Disk Rules <span class="count">{count} rules &middot; config v{version}</span></h3>
  <div style="font-size:11px;color:#94a3b8;margin-bottom:8px">From <code>server.storage.user_qos.disk_rules</code>. Each disk shows the zero-based index of the last matching rule; the last matching rule supplies the whole disk policy and an omitted budget disables that dimension.</div>
  <table>
  <thead><tr><th>#</th><th>Match</th><th>Read per disk</th><th>Write per disk</th><th>Share read/write bucket</th></tr></thead>
  <tbody>{rows}</tbody>
  </table>
</div>"#
    )
}

#[cfg(test)]
mod disk_error_tests {
    use super::*;

    fn embedded_table(html: &str, var: &str) -> serde_json::Value {
        let json = html
            .split_once(var)
            .unwrap_or_else(|| panic!("missing {var}"))
            .1
            .split_once(";</script>")
            .unwrap()
            .0;
        serde_json::from_str(json).expect("table json")
    }

    fn usage() -> HashMap<u32, StorageNodeChunkEngineUsage> {
        HashMap::from([(
            1,
            StorageNodeChunkEngineUsage {
                disks: vec![
                    hf3fs_client::ChunkEngineUsagePerDisk {
                        disk_path: "/data/<failed>".into(),
                        disk_error: true,
                        ..Default::default()
                    },
                    hf3fs_client::ChunkEngineUsagePerDisk {
                        disk_index: 1,
                        ..Default::default()
                    },
                ],
                fetched_at: "last success".into(),
                last_error: Some("RPC <failed>".into()),
            },
        )])
    }

    #[test]
    fn detail_shows_failed_disk_and_stale_error_without_usage_samples() {
        let html = chunk_engine_section(1, &HashMap::new(), &usage());
        assert!(html.contains(r#"class="badge red">IO_FAILED</span>"#));
        assert!(html.contains(r#"class="badge gray">NO_ERROR_REPORTED</span>"#));
        assert!(html.contains("1 I/O-failed disks"));
        assert!(html.contains(r#"class="badge yellow">STALE</span>"#));
        assert!(html.contains("fetched last success"));
        assert!(html.contains("RPC &lt;failed&gt;"));
        assert!(html.contains("/data/&lt;failed&gt;"));
    }

    #[test]
    fn disk_page_renders_only_the_disk_tables() {
        let mut info = RoutingInfo::default();
        for id in 1..=2 {
            info.nodes.insert(
                id.to_string(),
                hf3fs_client::NodeInfo {
                    node_type: hf3fs_client::NodeType::Storage,
                    ..Default::default()
                },
            );
        }
        let ctx = LayoutContext {
            title: "Disks",
            active_page: "storages",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/storages",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        };
        let space_info = HashMap::from([(
            1u32,
            StorageNodeSpaceInfo {
                disks: vec![
                    hf3fs_client::SpaceInfo {
                        path: "/data/disk0".into(),
                        capacity: 100,
                        free: 50,
                        media_type: hf3fs_client::DiskMediaType::SSD,
                        manufacturer: "Alpha".into(),
                        firmware: "fw0".into(),
                        ..Default::default()
                    },
                    hf3fs_client::SpaceInfo {
                        path: "/data/disk1".into(),
                        capacity: 100,
                        free: 50,
                        media_type: hf3fs_client::DiskMediaType::HDD,
                        manufacturer: "Beta".into(),
                        firmware: "fw1".into(),
                        ..Default::default()
                    },
                ],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(&ctx, &info, &health, &space_info, &usage(), None);
        // The node summary table and the top I/O-failed stats are gone.
        assert!(!html.contains("window.__CT_TABLE__="));
        assert!(!html.contains("I/O-failed /"));
        assert!(!html.contains("counts current, 0 stale"));
        // The Disks table is the core table; models and CE usage follow it.
        assert!(html.contains("window.__CT_STORAGE_DISKS__="));
        assert!(html.contains("Disk Models"));
        assert!(html.contains("window.__CT_STORAGE_CE__="));
        assert!(html.contains("Chunk Space by Size"));
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");
        let rows = disks["rows"].as_array().expect("rows");
        assert_eq!(rows.len(), 2);
        // Disk 0 is flagged by the chunk engine.
        assert_eq!(rows[0]["local_status"], "DAMAGED");
        assert_eq!(rows[1]["local_status"], "OK");
        assert_eq!(rows[0]["media_type"], "SSD");
        assert_eq!(rows[1]["media_type"], "HDD");
        let disk_columns = disks["columns"].as_array().expect("columns");
        assert!(disk_columns.iter().any(|column| {
            column["key"] == "manufacturer" && column["media_key"] == "media_type"
        }));
        assert!(disk_columns
            .iter()
            .any(|column| column["key"] == "media_type" && column["hidden"] == true));
        let models = embedded_table(&html, "window.__CT_STORAGE_DISK_MODELS__=");
        let model_rows = models["rows"].as_array().expect("model rows");
        assert_eq!(model_rows.len(), 2);
        assert_eq!(model_rows[0]["media_type"], "SSD");
        assert_eq!(model_rows[1]["media_type"], "HDD");
        assert!(models["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .any(|column| column["key"] == "manufacturer" && column["media_key"] == "media_type"));
        let ce = embedded_table(&html, "window.__CT_STORAGE_CE__=");
        assert!(ce["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .any(|column| column["key"] == "disk_error_status"));
    }

    #[test]
    fn qos_rule_index_and_rules_section_render_for_disks_and_models() {
        let mut info = RoutingInfo::default();
        info.nodes.insert(
            "1".to_string(),
            hf3fs_client::NodeInfo {
                node_type: hf3fs_client::NodeType::Storage,
                ..Default::default()
            },
        );
        let ctx = LayoutContext {
            title: "Disks",
            active_page: "storages",
            cluster_name: Some("cluster_hdd_test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/cluster_hdd_test/storages",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/cluster_hdd_test",
            default_cluster_prefix: "/cluster_hdd_test",
            topbar_extra: None,
        };
        let space_info = HashMap::from([(
            1u32,
            StorageNodeSpaceInfo {
                disks: vec![
                    hf3fs_client::SpaceInfo {
                        path: "/data/disk0".into(),
                        capacity: 100,
                        free: 50,
                        media_type: hf3fs_client::DiskMediaType::HDD,
                        manufacturer: "MODEL-HDD-A".into(),
                        qos_rule_index: Some(1),
                        ..Default::default()
                    },
                    hf3fs_client::SpaceInfo {
                        path: "/data/disk1".into(),
                        capacity: 100,
                        free: 50,
                        media_type: hf3fs_client::DiskMediaType::SSD,
                        manufacturer: "MODEL-SSD-A".into(),
                        qos_rule_index: None,
                        ..Default::default()
                    },
                ],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let snapshot = crate::qos_config::QosConfigSnapshot {
            rules: vec![
                crate::qos_config::QosDiskRule {
                    media_type: Some("HDD".to_string()),
                    read_bytes_per_disk: Some("10MB".to_string()),
                    read_iops_per_disk: Some(10),
                    share_read_write_bucket: true,
                    ..Default::default()
                },
                crate::qos_config::QosDiskRule {
                    media_type: Some("HDD".to_string()),
                    model_prefix: Some("MODEL-HDD".to_string()),
                    read_bytes_per_disk: Some("10MB".to_string()),
                    read_iops_per_disk: Some(10),
                    share_read_write_bucket: true,
                    ..Default::default()
                },
            ],
            config_version: 50,
            fetched_at: std::time::Instant::now(),
            last_error: None,
        };
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let html = list_page(
            &ctx,
            &info,
            &health,
            &space_info,
            &HashMap::new(),
            Some(&snapshot),
        );
        assert!(html.contains("QoS Disk Rules"));
        assert!(html.contains("2 rules &middot; config v50"));
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");
        let rows = disks["rows"].as_array().expect("rows");
        assert_eq!(rows[0]["qos_rule_index"], 1);
        assert!(rows[0]["qos_rule"]
            .as_str()
            .expect("qos rule html")
            .contains("#1 HDD MODEL-HDD*"));
        assert_eq!(rows[1]["qos_rule_index"], serde_json::Value::Null);
        assert!(rows[1]["qos_rule"]
            .as_str()
            .expect("qos rule html")
            .contains("No QoS disk rule matched"));
        assert!(rows[1]["qos_rule"]
            .as_str()
            .expect("qos rule html")
            .contains(">NONE</span>"));
        let models = embedded_table(&html, "window.__CT_STORAGE_DISK_MODELS__=");
        assert!(models["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .any(|column| column["key"] == "qos_rule"));
        assert!(models["rows"]
            .as_array()
            .expect("model rows")
            .iter()
            .any(|row| row["qos_rule"]
                .as_str()
                .is_some_and(|html| html.contains("#1 HDD MODEL-HDD*"))));

        let section = disk_section(
            &ctx,
            &health,
            1,
            &space_info,
            &HashMap::new(),
            Some(&snapshot),
        );
        assert!(section.contains("<th>QoS Rule</th>"));
        assert!(section.contains("#1 HDD MODEL-HDD*"));
    }
}

#[cfg(test)]
mod local_status_tests {
    use super::*;
    use hf3fs_client::{ChainInfo, ChainTargetInfo, PublicTargetState, TargetInfo};

    /// Node 1 carries the only serving target of a CRITICAL chain, node 2 has a
    /// syncing target, node 3 is OK.
    fn routing() -> RoutingInfo {
        let mut info = RoutingInfo::default();
        for id in [1u32, 2, 3] {
            info.nodes.insert(
                id.to_string(),
                hf3fs_client::NodeInfo {
                    node_type: hf3fs_client::NodeType::Storage,
                    status: hf3fs_client::NodeStatus::HeartbeatConnected,
                    ..Default::default()
                },
            );
        }
        let chain = |chain_id: u32, states: &[(u64, PublicTargetState)]| ChainInfo {
            chain_id,
            targets: states
                .iter()
                .map(|(target_id, public_state)| ChainTargetInfo {
                    target_id: *target_id,
                    public_state: *public_state,
                })
                .collect(),
            ..Default::default()
        };
        info.chains.insert(
            "100".to_string(),
            chain(
                100,
                &[
                    (1001, PublicTargetState::Serving),
                    (1002, PublicTargetState::Offline),
                ],
            ),
        );
        info.chains.insert(
            "101".to_string(),
            chain(
                101,
                &[
                    (1011, PublicTargetState::Serving),
                    (1012, PublicTargetState::Serving),
                    (1013, PublicTargetState::Syncing),
                ],
            ),
        );
        for (target_id, chain_id, node_id, disk_index) in [
            (1001u64, 100u32, 1u32, 0u32),
            (1002, 100, 1, 1),
            (1011, 101, 4, 0),
            (1012, 101, 5, 0),
            (1013, 101, 2, 0),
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
            title: "Disks",
            active_page: "storages",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/storages",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        }
    }

    fn embedded_table(html: &str, var: &str) -> serde_json::Value {
        let json = html
            .split_once(var)
            .unwrap_or_else(|| panic!("missing {var}"))
            .1
            .split_once(";</script>")
            .unwrap()
            .0;
        serde_json::from_str(json).expect("table json")
    }

    #[test]
    fn disk_tables_merge_damaged_and_offline_into_status_and_ce_drops_critical() {
        let info = routing();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let ctx = layout_context();

        // Cluster-wide Disks table: one Status column covers OK, SYNCING,
        // CRITICAL, OFFLINE and DAMAGED; no separate Damaged/Offline columns.
        let html = list_page(&ctx, &info, &health, &HashMap::new(), &HashMap::new(), None);
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");
        let disk_columns: Vec<&str> = disks["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .map(|column| column["key"].as_str().expect("key"))
            .collect();
        assert!(disk_columns.contains(&"local_status"));
        assert!(!disk_columns.contains(&"damaged"));
        assert!(!disk_columns.contains(&"offline"));
        assert!(!disk_columns.contains(&"critical"));
        let status_column = disks["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .find(|column| column["key"] == "local_status")
            .expect("status column");
        assert_eq!(
            status_column["values"],
            serde_json::json!(["OK", "SYNCING", "CRITICAL", "OFFLINE", "DAMAGED"])
        );
        // The cluster-wide Chunk Engine Usage table drops its Critical column.
        let ce = embedded_table(&html, "window.__CT_STORAGE_CE__=");
        assert!(!ce["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .any(|column| column["key"] == "critical"));

        // Per-node Disks + Chunk Engine Usage tables on the detail page.
        let space = HashMap::from([(
            1u32,
            crate::state::StorageNodeSpaceInfo {
                disks: vec![
                    hf3fs_client::SpaceInfo {
                        path: "/data/disk0".into(),
                        capacity: 100,
                        free: 50,
                        media_type: hf3fs_client::DiskMediaType::SSD,
                        ..Default::default()
                    },
                    // Disk 1 carries only an offline target.
                    hf3fs_client::SpaceInfo {
                        path: "/data/disk1".into(),
                        capacity: 100,
                        free: 50,
                        media_type: hf3fs_client::DiskMediaType::HDD,
                        ..Default::default()
                    },
                ],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let ce_usage = HashMap::from([(
            1u32,
            crate::state::StorageNodeChunkEngineUsage {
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
        let section = disk_section(&ctx, &health, 1, &space, &ce_usage, None);
        assert!(section.contains("<th>Status</th>"));
        assert!(!section.contains("<th>Type</th>"));
        assert!(section.contains(r#"class="media-with-label""#));
        assert!(section.contains(r#"class="media-badge is-ssd""#));
        assert!(section.contains(r#"class="media-badge is-hdd""#));
        assert!(!section.contains("<th>Damaged</th>"));
        assert!(!section.contains("<th>Offline</th>"));
        assert!(!section.contains("<th>Critical</th>"));
        // Disk 0 is damaged and its target is critical: DAMAGED wins.
        assert!(section.contains(r#"<span class="badge red">DAMAGED</span>"#));
        assert!(!section.contains(r#"<span class="badge orange">CRITICAL</span>"#));
        // Disk 1 carries only an offline target.
        assert!(section.contains(r#"<span class="badge red">OFFLINE</span>"#));
        // The Chunk Engine Usage table still reports the I/O failure of disk 0.
        assert!(section.contains(r#"<span class="badge red">IO_FAILED</span>"#));
    }

    fn space(disks: Vec<(u64, u64)>) -> crate::state::StorageNodeSpaceInfo {
        crate::state::StorageNodeSpaceInfo {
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
    fn global_disk_table_drops_hostname_and_sorts_by_status_then_usage() {
        let info = routing();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let ctx = layout_context();
        let space_info = HashMap::from([
            (1u32, space(vec![(100, 50), (100, 50)])),
            (2u32, space(vec![(100, 50)])),
            (3u32, space(vec![(100, 20), (100, 90)])),
        ]);
        let ce_usage = HashMap::from([(
            1u32,
            crate::state::StorageNodeChunkEngineUsage {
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

        let html = list_page(&ctx, &info, &health, &space_info, &ce_usage, None);
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");
        let columns: Vec<&str> = disks["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .map(|column| column["key"].as_str().expect("key"))
            .collect();
        assert!(!columns.contains(&"hostname"), "hostname column removed");
        assert!(
            disks.get("defaultSort").is_none(),
            "server order is the default"
        );

        let rows: Vec<(u64, u64, &str)> = disks["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .map(|row| {
                (
                    row["node_id"].as_u64().expect("node"),
                    row["disk_index"].as_u64().expect("disk"),
                    row["local_status"].as_str().expect("status"),
                )
            })
            .collect();
        // Status severity first (DAMAGED, OFFLINE, CRITICAL, SYNCING, OK), then
        // usage descending within the same status.
        assert_eq!(
            rows,
            vec![
                (1, 0, "DAMAGED"),
                (1, 1, "OFFLINE"),
                (2, 0, "SYNCING"),
                (3, 0, "OK"),
                (3, 1, "OK"),
            ]
        );
        assert_eq!(disks["rows"][3]["usage_pct"].as_f64().unwrap(), 80.0);
        assert_eq!(disks["rows"][4]["usage_pct"].as_f64().unwrap(), 10.0);
        assert!(disks["rows"][0].get("hostname").is_none());
    }

    #[test]
    fn disk_index_column_links_to_targets_filtered_by_node_and_disk() {
        let info = routing();
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let ctx = layout_context();
        let html = list_page(&ctx, &info, &health, &HashMap::new(), &HashMap::new(), None);
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");

        // The Disk # cell is rendered by table.js as
        // /targets?node_id=<node_id>&disk_index=<disk_index>; the row must
        // carry node_id for the client-side link to be complete.
        let disk_index_column = disks["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .find(|column| column["key"] == "disk_index")
            .expect("disk_index column");
        assert_eq!(disk_index_column["type"], "disklink");
        assert!(disks["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .all(|row| row["node_id"].is_u64()));
    }

    #[test]
    fn syncing_disk_status_shows_byte_weighted_progress() {
        let mut info = routing();
        // Chain 101: 1011/1012 serve with used size 800, 1013 syncs at 400,
        // so the disk (node 2, disk 0) holds 400 of its expected 800 bytes: 50%.
        for (target_id, used_size) in [("1011", 800u64), ("1012", 800), ("1013", 400)] {
            info.targets.get_mut(target_id).unwrap().used_size = used_size;
        }
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let ctx = layout_context();

        let html = list_page(&ctx, &info, &health, &HashMap::new(), &HashMap::new(), None);
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");
        let status_column = disks["columns"]
            .as_array()
            .expect("columns")
            .iter()
            .find(|column| column["key"] == "local_status")
            .expect("status column");
        assert_eq!(status_column["progress_key"], "local_status_progress");
        let row = disks["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .find(|row| row["node_id"] == 2 && row["disk_index"] == 0)
            .expect("node 2 disk 0 row");
        assert_eq!(row["local_status"], "SYNCING");
        assert_eq!(row["local_status_progress"].as_f64(), Some(50.0));

        // The per-node Disks table renders the same progress in the capsule.
        let space_info = HashMap::from([(2u32, space(vec![(100, 50)]))]);
        let section = disk_section(&ctx, &health, 2, &space_info, &HashMap::new(), None);
        assert!(section.contains(r#"class="badge yellow badge-sync""#));
        assert!(section.contains("50.0%"));
    }

    #[test]
    fn global_disk_table_sorts_syncing_disks_by_progress() {
        let mut info = RoutingInfo::default();
        for id in [1u32, 2] {
            info.nodes.insert(
                id.to_string(),
                hf3fs_client::NodeInfo {
                    node_type: hf3fs_client::NodeType::Storage,
                    status: hf3fs_client::NodeStatus::HeartbeatConnected,
                    ..Default::default()
                },
            );
        }
        let chain = |chain_id: u32, serving_id: u64, syncing_id: u64| ChainInfo {
            chain_id,
            targets: vec![
                ChainTargetInfo {
                    target_id: serving_id,
                    public_state: PublicTargetState::Serving,
                },
                ChainTargetInfo {
                    target_id: syncing_id,
                    public_state: PublicTargetState::Syncing,
                },
            ],
            ..Default::default()
        };
        info.chains
            .insert("100".to_string(), chain(100, 1001, 1002));
        info.chains
            .insert("101".to_string(), chain(101, 1011, 1012));
        let target = |target_id: u64, chain_id: u32, node_id: u32, public_state, used_size| {
            (
                target_id.to_string(),
                TargetInfo {
                    target_id,
                    chain_id,
                    node_id: Some(node_id),
                    disk_index: Some(0),
                    public_state,
                    used_size,
                    ..Default::default()
                },
            )
        };
        // The syncing replica on node 2 is 10% recovered and the one on node 1
        // is 90%, so the least recovered disk comes first in the SYNCING group.
        info.targets = HashMap::from([
            target(1001, 100, 9, PublicTargetState::Serving, 1_000),
            target(1002, 100, 1, PublicTargetState::Syncing, 900),
            target(1011, 101, 9, PublicTargetState::Serving, 1_000),
            target(1012, 101, 2, PublicTargetState::Syncing, 100),
        ]);
        let health = crate::chain_health::ChainHealth::from_routing_info(&info);
        let ctx = layout_context();
        let html = list_page(&ctx, &info, &health, &HashMap::new(), &HashMap::new(), None);
        let disks = embedded_table(&html, "window.__CT_STORAGE_DISKS__=");
        let order: Vec<(u64, u64)> = disks["rows"]
            .as_array()
            .expect("rows")
            .iter()
            .map(|row| {
                (
                    row["node_id"].as_u64().expect("node"),
                    row["disk_index"].as_u64().expect("disk"),
                )
            })
            .collect();
        assert_eq!(order, vec![(2, 0), (1, 0)]);
        assert_eq!(
            disks["rows"][0]["local_status_progress"].as_f64(),
            Some(10.0)
        );
        assert_eq!(
            disks["rows"][1]["local_status_progress"].as_f64(),
            Some(90.0)
        );
    }
}

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

/// Fixed color palette for chunk sizes (cycles if more than 8 sizes).
const CHUNK_SIZE_COLORS: &[&str] = &[
    "#6366f1", // indigo  — smallest chunk size
    "#3b82f6", // blue
    "#06b6d4", // cyan
    "#10b981", // emerald
    "#84cc16", // lime
    "#eab308", // yellow
    "#f97316", // orange
    "#ef4444", // red
];

/// Render the chunk engine usage section for a storage node.
///
/// Layout: a table with one row per disk, one stacked bar showing how each
/// chunk size uses the disk, plus legend and numeric columns.
pub fn chunk_engine_section(
    node_id: u32,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
) -> String {
    let ce = match chunk_engine_usage.get(&node_id) {
        Some(ce) if !ce.disks.is_empty() => ce,
        Some(ce) if ce.last_error.is_some() => {
            return format!(
                r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Chunk Engine Usage</h3>
  <p style="color:#ef4444;font-size:13px">{}</p>
</div>"#,
                components::html_escape(ce.last_error.as_deref().unwrap_or(""))
            );
        }
        _ => {
            return r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Chunk Engine Usage</h3>
  <p style="color:#94a3b8;font-size:13px">Not yet available (polling in progress, or node does not use chunk engine).</p>
</div>"#.to_string();
        }
    };

    // Collect all chunk sizes across all disks, sorted ascending.
    let mut all_sizes: Vec<u64> = ce
        .disks
        .iter()
        .flat_map(|d| d.usage_by_size.iter().map(|u| u.chunk_size))
        .collect();
    all_sizes.sort_unstable();
    all_sizes.dedup();

    // Build a disk-capacity lookup from space_info.
    let disk_capacities: Vec<u64> = space_info
        .get(&node_id)
        .map(|si| si.disks.iter().map(|d| d.capacity).collect())
        .unwrap_or_default();

    // Color map: chunk_size -> color
    let color_map: HashMap<u64, &str> = all_sizes
        .iter()
        .enumerate()
        .map(|(i, &sz)| (sz, CHUNK_SIZE_COLORS[i % CHUNK_SIZE_COLORS.len()]))
        .collect();

    // ── Legend with per-size aggregate tooltip ───────────────────────────
    let mut legend = String::new();
    for &sz in &all_sizes {
        let color = color_map[&sz];
        let label = components::format_bytes(sz);
        let total_alloc: u64 = ce
            .disks
            .iter()
            .flat_map(|d| d.usage_by_size.iter())
            .filter(|u| u.chunk_size == sz)
            .map(|u| u.allocated_size)
            .sum();
        let total_rsvd: u64 = ce
            .disks
            .iter()
            .flat_map(|d| d.usage_by_size.iter())
            .filter(|u| u.chunk_size == sz)
            .map(|u| u.reserved_size)
            .sum();
        let total_data = total_alloc.saturating_sub(total_rsvd);
        let tooltip = format!(
            "{label} (all disks) — allocated: {} (data: {} + reserved: {})",
            components::format_bytes(total_alloc),
            components::format_bytes(total_data),
            components::format_bytes(total_rsvd),
        );
        use std::fmt::Write;
        let _ = write!(
            legend,
            r#"<span title="{tooltip}" style="display:inline-flex;align-items:center;gap:4px;margin-right:12px;font-size:12px;cursor:default"><span style="display:inline-block;width:10px;height:10px;border-radius:2px;background:{color}"></span>{label}</span>"#
        );
    }

    // ── Rows ─────────────────────────────────────────────────────────────
    let mut disk_rows: Vec<&hf3fs_client::ChunkEngineUsagePerDisk> = ce.disks.iter().collect();
    disk_rows.sort_by_key(|d| d.disk_index);

    let mut rows = String::new();
    for disk in &disk_rows {
        let cap = disk_capacities
            .get(disk.disk_index as usize)
            .copied()
            .unwrap_or(0);
        let path = components::html_escape(&disk.disk_path);
        let disk_status = components::status_badge(disk_error_status(disk));

        // Build per-size lookup for this disk.
        let size_data: HashMap<u64, &hf3fs_client::ChunkEngineUsageBySize> = disk
            .usage_by_size
            .iter()
            .map(|u| (u.chunk_size, u))
            .collect();

        // Total allocated for the "X% used" label next to the bar.
        let total_alloc: u64 = disk.usage_by_size.iter().map(|u| u.allocated_size).sum();
        let total_pct = if cap > 0 {
            total_alloc as f64 / cap as f64 * 100.0
        } else {
            0.0
        };
        let total_str = components::format_bytes(total_alloc);
        let cap_str = components::format_bytes(cap);

        // Build stacked bar blocks; each block carries its own per-size tooltip.
        let mut blocks = String::new();
        for &sz in &all_sizes {
            let u = match size_data.get(&sz) {
                Some(u) if u.allocated_size > 0 => u,
                _ => continue,
            };
            let color = color_map[&sz];
            let label = components::format_bytes(sz);
            let chunk_data = u.allocated_size.saturating_sub(u.reserved_size);
            let chunk_pct = if cap > 0 {
                chunk_data as f64 / cap as f64 * 100.0
            } else {
                0.0
            };
            let rsvd_pct = if cap > 0 {
                u.reserved_size as f64 / cap as f64 * 100.0
            } else {
                0.0
            };
            let alloc_pct = if cap > 0 {
                u.allocated_size as f64 / cap as f64 * 100.0
            } else {
                0.0
            };
            let tooltip = format!(
                "{label}: {alloc_pct:.1}% allocated ({} data + {} reserved) | groups full/active/empty: {}/{}/{}",
                components::format_bytes(chunk_data),
                components::format_bytes(u.reserved_size),
                u.full_groups, u.active_groups, u.empty_groups,
            );
            if chunk_pct >= 0.01 {
                blocks.push_str(&format!(
                    r#"<div title="{tooltip}" style="width:{chunk_pct:.2}%;background:{color};height:100%;opacity:0.9;flex-shrink:0;cursor:default"></div>"#,
                ));
            }
            if rsvd_pct >= 0.01 {
                blocks.push_str(&format!(
                    r#"<div title="{tooltip}" style="width:{rsvd_pct:.2}%;background:{color};height:100%;opacity:0.35;flex-shrink:0;cursor:default"></div>"#,
                ));
            }
        }
        let bar = format!(
            r#"<div style="display:flex;align-items:center;gap:8px">
  <div style="flex:1;display:flex;height:14px;background:#f1f5f9;border-radius:4px;overflow:hidden">{blocks}</div>
  <span style="font-size:11px;color:#64748b;white-space:nowrap;min-width:48px;text-align:right" title="{total_str} / {cap_str}">{total_pct:.1}%</span>
</div>"#,
        );

        use std::fmt::Write;
        let _ = write!(
            rows,
            r#"<tr>
  <td style="font-size:11px;white-space:nowrap">{path}</td>
  <td>{disk_status}</td>
  <td style="padding:6px 8px">{bar}</td>
</tr>"#,
        );
    }

    let fetched_at = components::html_escape(&ce.fetched_at);
    let failed_disks = ce.disks.iter().filter(|disk| disk.disk_error).count();
    let polling_status = components::status_badge(ce.polling_status());
    let polling_error = ce
        .last_error
        .as_deref()
        .map(|err| format!(" &middot; {}", components::html_escape(err)))
        .unwrap_or_default();
    format!(
        r#"<div class="detail-card" style="grid-column: 1 / -1">
  <div style="display:flex;justify-content:space-between;align-items:baseline;margin-bottom:10px">
    <h3 style="margin:0">Chunk Engine Usage
      <span style="font-size:12px;font-weight:400;color:#94a3b8;margin-left:8px">fetched {fetched_at}</span>
    </h3>
    <div>{legend}</div>
  </div>
  <p style="font-size:12px">{failed_disks} I/O-failed disks &middot; {polling_status}{polling_error}</p>
  <div style="font-size:11px;color:#64748b;margin-bottom:6px">IO_FAILED: disk I/O failure triggered target offline. NO_ERROR_REPORTED also covers older servers that omit this flag.</div>
  <div style="font-size:11px;color:#94a3b8;margin-bottom:6px">Solid = chunk data &nbsp; Faded = reserved (within allocated) &nbsp; Hover bar segments for per-chunk-size detail</div>
  <table>
  <thead><tr>
    <th style="width:1%;white-space:nowrap">Disk Path</th><th>I/O Failure</th><th>Usage</th>
  </tr></thead>
  <tbody>{rows}</tbody>
  </table>
</div>"#,
    )
}

/// Render the cluster-wide chunk space totals grouped by real in-use chunk size.
///
/// Columns are the chunk sizes that actually hold allocated space on the
/// (already filtered) visible storage nodes; rows are allocated, reserved, and
/// used (= allocated − reserved, i.e. chunk data) bytes summed over every disk.
fn chunk_space_section(
    nodes: &[(u32, &hf3fs_client::NodeInfo)],
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
) -> String {
    let mut totals: std::collections::BTreeMap<u64, (u64, u64)> = std::collections::BTreeMap::new();
    for (node_id, _) in nodes {
        let Some(ce) = chunk_engine_usage.get(node_id) else {
            continue;
        };
        for disk in &ce.disks {
            for usage in &disk.usage_by_size {
                let entry = totals.entry(usage.chunk_size).or_insert((0, 0));
                entry.0 = entry.0.saturating_add(usage.allocated_size);
                entry.1 = entry.1.saturating_add(usage.reserved_size);
            }
        }
    }
    // Only sizes that really occupy space are shown; configured-but-unused
    // chunk sizes never become columns.
    totals.retain(|_, (allocated, _)| *allocated > 0);

    if totals.is_empty() {
        return r#"<h3 style="margin-top:24px">Chunk Space by Size</h3>
<p style="color:#94a3b8;font-size:13px">No chunk engine usage data available yet.</p>"#
            .to_string();
    }

    let cell = |value: u64| {
        format!(
            r#"<td style="text-align:right;font-variant-numeric:tabular-nums;white-space:nowrap" title="{value} bytes">{}</td>"#,
            components::format_bytes(value),
        )
    };

    let mut header = String::from(r#"<th>Space / Chunk Size</th>"#);
    let mut allocated_cells = String::new();
    let mut reserved_cells = String::new();
    let mut used_cells = String::new();
    for (size, (allocated, reserved)) in &totals {
        use std::fmt::Write;
        let _ = write!(
            header,
            r#"<th style="text-align:right;white-space:nowrap">{}</th>"#,
            components::format_bytes(*size),
        );
        allocated_cells.push_str(&cell(*allocated));
        reserved_cells.push_str(&cell(*reserved));
        used_cells.push_str(&cell(allocated.saturating_sub(*reserved)));
    }

    format!(
        r#"<h3 style="margin-top:24px">Chunk Space by Size</h3>
<div style="font-size:11px;color:#94a3b8;margin-bottom:6px">One column per chunk size that is really in use. Totals cover every disk of the visible storage nodes and include the last reported sample from stale nodes. Used = allocated &minus; reserved (chunk data); reserved is preallocated space inside allocated groups still waiting for data.</div>
<table>
<thead><tr>{header}</tr></thead>
<tbody>
<tr><td style="font-weight:600">Allocated</td>{allocated_cells}</tr>
<tr><td style="font-weight:600">Reserved</td>{reserved_cells}</tr>
<tr><td style="font-weight:600">Used</td>{used_cells}</tr>
</tbody>
</table>"#
    )
}

/// Storage node list page.
pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    qos_config: Option<&QosConfigSnapshot>,
) -> String {
    // Collect all storage nodes sorted by node_id.
    let mut nodes: Vec<(u32, &hf3fs_client::NodeInfo)> = info
        .nodes
        .iter()
        .filter(|(_, n)| n.node_type == hf3fs_client::NodeType::Storage)
        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v))
        .collect();
    nodes.sort_by_key(|(id, _)| *id);

    let cluster_prefix = js_str(ctx.cluster_prefix);

    // --- Disk-level CT table: all disks across all storage nodes ---
    // The disk set is the union of the spaceInfo samples, chunk-engine samples
    // and routing targets, so disks of offline/failed nodes are listed too
    // (with an unknown path/capacity). Rows are pre-sorted by status severity,
    // then by recovery progress for SYNCING disks (least recovered first), then
    // by usage descending; the table engine keeps this order while no default
    // sort column is set.
    let mut target_disks: HashMap<u32, std::collections::HashSet<u32>> = HashMap::new();
    for target in info.targets.values() {
        if let (Some(node_id), Some(disk_index)) = (target.node_id, target.disk_index) {
            target_disks.entry(node_id).or_default().insert(disk_index);
        }
    }
    let mut disk_rows: Vec<(u8, f64, f64, u32, u32, String)> = Vec::new();
    for (node_id, _node) in &nodes {
        let mut disk_indexes: std::collections::BTreeSet<u32> = std::collections::BTreeSet::new();
        if let Some(si) = space_info.get(node_id) {
            disk_indexes.extend(0..si.disks.len() as u32);
        }
        if let Some(ce) = chunk_engine_usage.get(node_id) {
            disk_indexes.extend(ce.disks.iter().map(|disk| disk.disk_index));
        }
        if let Some(disks) = target_disks.get(node_id) {
            disk_indexes.extend(disks.iter().copied());
        }
        for di in disk_indexes {
            let disk = space_info
                .get(node_id)
                .and_then(|si| si.disks.get(di as usize));
            let ce_disk = chunk_engine_usage
                .get(node_id)
                .and_then(|ce| ce.disks.iter().find(|ce_disk| ce_disk.disk_index == di));
            let cap = disk.map(|disk| disk.capacity).unwrap_or(0);
            let free = disk.map(|disk| disk.free).unwrap_or(0);
            let used = cap.saturating_sub(free);
            let usage_pct = (cap > 0).then(|| used as f64 / cap as f64 * 100.0);
            let path = disk
                .map(|disk| disk.path.as_str())
                .or_else(|| ce_disk.map(|disk| disk.disk_path.as_str()))
                .filter(|path| !path.is_empty())
                .map(js_str)
                .unwrap_or_else(|| "-".to_string());
            let manufacturer = disk
                .map(|disk| js_str(&disk.manufacturer))
                .unwrap_or_else(|| "-".to_string());
            let firmware = disk
                .map(|disk| js_str(&disk.firmware))
                .unwrap_or_else(|| "-".to_string());
            let media_type = components::disk_media_str(
                disk.map(|disk| disk.media_type)
                    .unwrap_or(DiskMediaType::Unknown),
            );
            let qos_rule_index = disk.and_then(|disk| disk.qos_rule_index);
            let qos_rule_index_json = qos_rule_index
                .map(|index| index.to_string())
                .unwrap_or_else(|| "null".to_string());
            let qos_rule = js_str(&components::qos_rule_badge(qos_config, qos_rule_index));
            let damaged = ce_disk.is_some_and(|ce_disk| ce_disk.disk_error);
            let local_status = health.disk_status(*node_id, di, damaged);
            // Recovery progress is only shown and ranked while the disk itself
            // is SYNCING (a CRITICAL/DAMAGED/OFFLINE disk wins over recovery).
            let sync_progress = (local_status == "SYNCING")
                .then(|| health.disk_sync_progress(*node_id, di))
                .flatten();
            let local_status_progress = sync_progress
                .map(|pct| format!("{pct:.1}"))
                .unwrap_or_else(|| "null".to_string());
            let row = format!(
                r#"{{"node_id":{node_id},"disk_index":{di},"media_type":"{media_type}","path":"{path}","capacity":{},"free":{},"usage_pct":{},"local_status":"{local_status}","local_status_progress":{local_status_progress},"manufacturer":"{manufacturer}","firmware":"{firmware}","qos_rule_index":{qos_rule_index_json},"qos_rule":"{qos_rule}"}}"#,
                disk.map(|disk| disk.capacity.to_string())
                    .unwrap_or_else(|| "null".to_string()),
                disk.map(|disk| disk.free.to_string())
                    .unwrap_or_else(|| "null".to_string()),
                usage_pct
                    .map(|pct| format!("{pct:.1}"))
                    .unwrap_or_else(|| "null".to_string()),
            );
            disk_rows.push((
                disk_status_order(local_status),
                sync_progress.unwrap_or(-1.0),
                usage_pct.unwrap_or(0.0),
                *node_id,
                di,
                row,
            ));
        }
    }
    disk_rows.sort_by(|a, b| {
        a.0.cmp(&b.0)
            .then(a.1.total_cmp(&b.1))
            .then(b.2.total_cmp(&a.2))
            .then(a.3.cmp(&b.3))
            .then(a.4.cmp(&b.4))
    });
    let disk_rows_json = format!(
        "[{}]",
        disk_rows
            .iter()
            .map(|row| row.5.as_str())
            .collect::<Vec<_>>()
            .join(",")
    );

    let disk_columns_json = concat!(
        r#"["#,
        r#"{"key":"node_id","label":"Node ID","type":"link","entity":"nodes"},"#,
        r#"{"key":"disk_index","label":"Disk #","type":"disklink"},"#,
        r#"{"key":"path","label":"Path","type":"text"},"#,
        r#"{"key":"capacity","label":"Capacity","type":"bytes"},"#,
        r#"{"key":"free","label":"Free","type":"bytes"},"#,
        r#"{"key":"usage_pct","label":"Usage","type":"bar"},"#,
        r#"{"key":"local_status","label":"Status","type":"enum","values":["OK","SYNCING","CRITICAL","OFFLINE","DAMAGED"],"progress_key":"local_status_progress"},"#,
        r#"{"key":"manufacturer","label":"Manufacturer","type":"text","media_key":"media_type"},"#,
        r#"{"key":"firmware","label":"Firmware","type":"text"},"#,
        r#"{"key":"qos_rule","label":"QoS Rule","type":"html","style":"white-space:nowrap"},"#,
        r#"{"key":"media_type","label":"Type","type":"enum","values":["SSD","HDD"],"render":"media","hidden":true}"#,
        r#"]"#,
    );

    // --- Disk model statistics: (manufacturer, firmware) -> per-model summary ---
    struct ModelStat {
        media: DiskMediaType,
        count: usize,
        qos_rule_indices: std::collections::BTreeSet<Option<u32>>,
    }
    let mut model_stats: std::collections::BTreeMap<(&str, &str), ModelStat> =
        std::collections::BTreeMap::new();
    for (node_id, _) in &nodes {
        if let Some(si) = space_info.get(node_id) {
            for disk in &si.disks {
                let entry = model_stats
                    .entry((disk.manufacturer.as_str(), disk.firmware.as_str()))
                    .or_insert_with(|| ModelStat {
                        media: disk.media_type,
                        count: 0,
                        qos_rule_indices: std::collections::BTreeSet::new(),
                    });
                entry.count += 1;
                entry.qos_rule_indices.insert(disk.qos_rule_index);
            }
        }
    }
    let mut model_rows_json = String::from('[');
    for (i, ((manufacturer, firmware), stat)) in model_stats.iter().enumerate() {
        if i > 0 {
            model_rows_json.push(',');
        }
        let media = components::disk_media_str(stat.media);
        let count = stat.count;
        let qos_rule = js_str(&qos_rule_badges(
            qos_config,
            stat.qos_rule_indices.iter().copied(),
        ));
        model_rows_json.push_str(&format!(
            r#"{{"manufacturer":"{}","media_type":"{media}","firmware":"{}","disk_count":{count},"qos_rule":"{qos_rule}"}}"#,
            js_str(manufacturer),
            js_str(firmware),
        ));
    }
    model_rows_json.push(']');

    let model_columns_json = concat!(
        r#"["#,
        r#"{"key":"manufacturer","label":"Manufacturer","type":"text","media_key":"media_type"},"#,
        r#"{"key":"firmware","label":"Firmware","type":"text"},"#,
        r#"{"key":"qos_rule","label":"QoS Rule","type":"html","style":"white-space:nowrap"},"#,
        r#"{"key":"disk_count","label":"Disks","type":"id"}"#,
        r#"]"#,
    );

    let model_count = model_stats.len();

    // --- Global disk-level Chunk Engine Usage table ---
    // Collect all chunk sizes across all nodes/disks for a global color map.
    let mut all_ce_sizes: Vec<u64> = chunk_engine_usage
        .values()
        .flat_map(|ce| ce.disks.iter())
        .flat_map(|d| d.usage_by_size.iter().map(|u| u.chunk_size))
        .collect();
    all_ce_sizes.sort_unstable();
    all_ce_sizes.dedup();
    let ce_color_map: HashMap<u64, &str> = all_ce_sizes
        .iter()
        .enumerate()
        .map(|(i, &sz)| (sz, CHUNK_SIZE_COLORS[i % CHUNK_SIZE_COLORS.len()]))
        .collect();

    let mut ce_rows_json = String::from('[');
    let mut ce_row_idx = 0usize;
    for (node_id, node) in &nodes {
        let ce = match chunk_engine_usage.get(node_id) {
            Some(ce) => ce,
            None => continue,
        };
        let disk_caps: Vec<u64> = space_info
            .get(node_id)
            .map(|si| si.disks.iter().map(|d| d.capacity).collect())
            .unwrap_or_default();
        for disk in &ce.disks {
            let cap = disk_caps
                .get(disk.disk_index as usize)
                .copied()
                .unwrap_or(0);
            let total_alloc: u64 = disk.usage_by_size.iter().map(|u| u.allocated_size).sum();
            let usage_pct = if cap > 0 {
                total_alloc as f64 / cap as f64 * 100.0
            } else {
                0.0
            };

            // Build stacked bar (same style as per-node chunk_engine_section).
            let mut blocks = String::new();
            let size_data: HashMap<u64, &hf3fs_client::ChunkEngineUsageBySize> = disk
                .usage_by_size
                .iter()
                .map(|u| (u.chunk_size, u))
                .collect();
            for &sz in &all_ce_sizes {
                let u = match size_data.get(&sz) {
                    Some(u) if u.allocated_size > 0 => u,
                    _ => continue,
                };
                let color = ce_color_map[&sz];
                let label = components::format_bytes(sz);
                let chunk_data = u.allocated_size.saturating_sub(u.reserved_size);
                let chunk_pct = if cap > 0 {
                    chunk_data as f64 / cap as f64 * 100.0
                } else {
                    0.0
                };
                let rsvd_pct = if cap > 0 {
                    u.reserved_size as f64 / cap as f64 * 100.0
                } else {
                    0.0
                };
                let alloc_pct = if cap > 0 {
                    u.allocated_size as f64 / cap as f64 * 100.0
                } else {
                    0.0
                };
                let tooltip = format!(
                    "{label}: {alloc_pct:.1}% allocated ({} data + {} reserved) | groups full/active/empty: {}/{}/{}",
                    components::format_bytes(chunk_data),
                    components::format_bytes(u.reserved_size),
                    u.full_groups, u.active_groups, u.empty_groups,
                );
                if chunk_pct >= 0.01 {
                    blocks.push_str(&format!(
                        r#"<div title="{tooltip}" style="width:{chunk_pct:.2}%;background:{color};height:100%;opacity:0.9;flex-shrink:0;cursor:default"></div>"#,
                    ));
                }
                if rsvd_pct >= 0.01 {
                    blocks.push_str(&format!(
                        r#"<div title="{tooltip}" style="width:{rsvd_pct:.2}%;background:{color};height:100%;opacity:0.35;flex-shrink:0;cursor:default"></div>"#,
                    ));
                }
            }
            let bar_html = format!(
                r#"<div style="display:flex;align-items:center;gap:6px"><div style="flex:1;display:flex;height:12px;background:#f1f5f9;border-radius:3px;overflow:hidden;min-width:120px">{blocks}</div><span style="font-size:11px;color:#64748b;white-space:nowrap">{usage_pct:.1}%</span></div>"#,
            );

            // Node links to the storage detail; the disk index links to the
            // Targets page filtered to that disk and carries the media pill.
            let detail_url = format!("{}/storages/{}", ctx.cluster_prefix, node_id);
            let disk_index_link = components::disk_index_target_link(
                ctx.cluster_prefix,
                Some(*node_id),
                Some(disk.disk_index),
                crate::state::disk_media_at(space_info, *node_id, disk.disk_index),
            );
            let node_disk = format!(
                r#"<a href="{detail_url}" class="id-link">{node_id}</a> / {disk_index_link}"#
            );

            let hostname = js_str(&node.app.hostname);
            let disk_status = disk_error_status(disk);
            let polling_status = ce.polling_status();
            let fetched_at = js_str(&ce.fetched_at);
            if ce_row_idx > 0 {
                ce_rows_json.push(',');
            }
            ce_rows_json.push_str(&format!(
                r#"{{"node_disk":"{}","hostname":"{hostname}","disk_error_status":"{disk_status}","polling_status":"{polling_status}","fetched_at":"{fetched_at}","usage_pct":{usage_pct:.1},"ce_bar":"{}"}}"#,
                js_str(&node_disk),
                js_str(&bar_html),
            ));
            ce_row_idx += 1;
        }
    }
    ce_rows_json.push(']');

    let ce_columns_json = concat!(
        r#"["#,
        r#"{"key":"node_disk","label":"Node / Disk","type":"html","style":"width:1%;white-space:nowrap"},"#,
        r#"{"key":"disk_error_status","label":"I/O Failure","type":"enum","values":["IO_FAILED","NO_ERROR_REPORTED"]},"#,
        r#"{"key":"polling_status","label":"Data","type":"enum","values":["CURRENT","STALE"]},"#,
        r#"{"key":"fetched_at","label":"Fetched At","type":"text"},"#,
        r#"{"key":"ce_bar","label":"Chunk Engine Usage","type":"html"},"#,
        r#"{"key":"usage_pct","label":"","type":"id","hidden":true}"#,
        r#"]"#,
    );

    // Legend for chunk sizes.
    let mut ce_legend = String::new();
    for &sz in &all_ce_sizes {
        let color = ce_color_map[&sz];
        let label = components::format_bytes(sz);
        use std::fmt::Write;
        let _ = write!(
            ce_legend,
            r#"<span style="display:inline-flex;align-items:center;gap:4px;margin-right:12px;font-size:12px"><span style="display:inline-block;width:10px;height:10px;border-radius:2px;background:{color}"></span>{label}</span>"#
        );
    }
    let ce_disk_count = ce_row_idx;
    let chunk_space = chunk_space_section(&nodes, chunk_engine_usage);
    let qos_rules = qos_rules_section(qos_config);

    let content = format!(
        r#"<script>window.__CT_STORAGE_DISKS__={{"columns":{disk_columns_json},"rows":{disk_rows_json},"cluster_prefix":"{cluster_prefix}","table_id":"storage_disks","defaultPerPage":20}};</script>
<div id="ct-storage-disks" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
<h3 style="margin-top:24px">Disk Models ({model_count})</h3>
<script>window.__CT_STORAGE_DISK_MODELS__={{"columns":{model_columns_json},"rows":{model_rows_json},"cluster_prefix":"{cluster_prefix}","table_id":"storage_disk_models","defaultSort":"disk_count","defaultSortDir":"desc"}};</script>
<div id="ct-storage-disk-models" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
{qos_rules}
<h3 style="margin-top:24px">Chunk Engine Usage ({ce_disk_count} disks)</h3>
<div style="margin-bottom:6px;font-size:11px;color:#94a3b8">Solid = chunk data &nbsp; Faded = reserved (within allocated) &nbsp; Hover bar segments for per-chunk-size detail</div>
<div style="margin-bottom:8px">{ce_legend}</div>
<script>window.__CT_STORAGE_CE__={{"columns":{ce_columns_json},"rows":{ce_rows_json},"cluster_prefix":"{cluster_prefix}","table_id":"storage_ce","defaultSort":"usage_pct","defaultSortDir":"desc","defaultPerPage":20}};</script>
<div id="ct-storage-ce" class="ct-root">
<table><thead><tr></tr></thead><tbody></tbody></table>
<div class="ct-footer"></div>
</div>
{chunk_space}"#
    );

    components::layout(ctx, &content)
}

/// Extract the disk table section for embedding in the node detail page.
pub fn disk_section(
    ctx: &LayoutContext,
    health: &crate::chain_health::ChainHealth,
    node_id: u32,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    qos_config: Option<&QosConfigSnapshot>,
) -> String {
    // Disks table.
    let disk_rows_html = if let Some(si) = space_info.get(&node_id) {
        if si.disks.is_empty() {
            r#"<p style="color:#94a3b8;font-size:13px">No disks reported.</p>"#.to_string()
        } else {
            let mut rows = String::new();
            for (idx, disk) in si.disks.iter().enumerate() {
                let path = components::html_escape(&disk.path);
                let capacity = components::format_bytes(disk.capacity);
                let free = components::format_bytes(disk.free);
                let manufacturer = components::html_escape(&disk.manufacturer);
                let firmware = components::html_escape(&disk.firmware);
                let manufacturer =
                    components::disk_media_manufacturer(disk.media_type, &manufacturer);

                let used = disk.capacity.saturating_sub(disk.free);
                let usage_pct = if disk.capacity > 0 {
                    used as f64 / disk.capacity as f64 * 100.0
                } else {
                    0.0
                };
                let usage_bar = components::usage_bar(usage_pct);
                let damaged = chunk_engine_usage
                    .get(&node_id)
                    .and_then(|ce| {
                        ce.disks
                            .iter()
                            .find(|ce_disk| ce_disk.disk_index == idx as u32)
                    })
                    .is_some_and(|ce_disk| ce_disk.disk_error);
                let local_status = health.disk_status(node_id, idx as u32, damaged);
                let sync_progress = if local_status == "SYNCING" {
                    health.disk_sync_progress(node_id, idx as u32)
                } else {
                    None
                };
                let local_status =
                    components::status_badge_with_progress(local_status, sync_progress);

                // Disk index links to targets page filtered by node_id + disk_index.
                let targets_url = format!(
                    "{}/targets?node_id={}&disk_index={}",
                    ctx.cluster_prefix, node_id, idx
                );
                let disk_idx_link = format!(r#"<a href="{targets_url}" class="id-link">{idx}</a>"#);
                let qos_rule = components::qos_rule_badge(qos_config, disk.qos_rule_index);
                rows.push_str(&format!(
                    r#"<tr>
  <td>{disk_idx_link}</td>
  <td style="font-size:12px">{path}</td>
  <td>{local_status}</td>
  <td>{capacity}</td>
  <td>{free}</td>
  <td style="min-width:140px">{usage_bar}</td>
  <td>{manufacturer}</td>
  <td>{firmware}</td>
  <td>{qos_rule}</td>
</tr>"#,
                ));
            }
            format!(
                r#"<table>
<thead><tr>
  <th>Disk #</th>
  <th>Path</th>
  <th>Status</th>
  <th>Capacity</th>
  <th>Free</th>
  <th>Usage</th>
  <th>Manufacturer</th>
  <th>Firmware</th>
  <th>QoS Rule</th>
</tr></thead>
<tbody>{rows}</tbody>
</table>"#
            )
        }
    } else {
        r#"<p style="color:#94a3b8;font-size:13px">No disk data available yet.</p>"#.to_string()
    };

    let disk_count = space_info
        .get(&node_id)
        .map(|si| si.disks.len())
        .unwrap_or(0);

    // Fetched-at / error shown inline next to the card title.
    let title_meta = if let Some(si) = space_info.get(&node_id) {
        let fetched_at = components::html_escape(&si.fetched_at);
        let error_part = if let Some(err) = &si.last_error {
            format!(
                r#" &middot; <span style="color:#ef4444">{}</span>"#,
                components::html_escape(err)
            )
        } else {
            String::new()
        };
        format!(
            r#"<span style="font-size:12px;font-weight:400;color:#94a3b8;margin-left:8px">fetched {fetched_at}{error_part}</span>"#
        )
    } else {
        String::new()
    };

    let disks_card = format!(
        r#"<div class="detail-card" style="grid-column: 1 / -1">
  <h3>Disks ({disk_count}){title_meta}</h3>
  {disk_rows_html}
</div>"#,
    );

    let ce_card = chunk_engine_section(node_id, space_info, chunk_engine_usage);

    format!("{disks_card}\n{ce_card}")
}

/// Storage node detail page (kept for the /storages/{id} route).
pub fn detail_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_engine_usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
    qos_config: Option<&QosConfigSnapshot>,
    id: &str,
) -> String {
    let node_id: u32 = id.parse().unwrap_or(0);

    let node = match info.nodes.get(id) {
        Some(n) => n,
        None => return components::not_found_page(ctx, "Storage Node", id),
    };

    let status_str = components::node_status_str(&node.status);
    let type_str = components::node_type_str(&node.node_type);
    let config_str = components::config_status_str(&node.config_status);
    let release_str = components::format_release_version(&node.app.release_version);
    let badge_status = components::status_badge(status_str);
    let local_status_badge = components::status_badge(health.node_local_status(node_id));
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

    let extra = disk_section(
        ctx,
        health,
        node_id,
        space_info,
        chunk_engine_usage,
        qos_config,
    );
    let back_url = format!("{}/storages", ctx.cluster_prefix);

    let content = format!(
        r#"<div class="header">
  <h1>Storage Node {node_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to Disks</a></div>
</div>
<div class="detail-grid" style="grid-template-columns: 1fr 1fr">
  {info_card}
</div>
{extra}"#,
    );

    components::layout(ctx, &content)
}

#[cfg(test)]
mod chunk_space_tests {
    use super::*;
    use hf3fs_client::{ChunkEngineUsageBySize, ChunkEngineUsagePerDisk, NodeInfo, NodeType};

    fn storage_node() -> NodeInfo {
        NodeInfo {
            node_type: NodeType::Storage,
            ..Default::default()
        }
    }

    fn sample(chunk_size: u64, allocated_size: u64, reserved_size: u64) -> ChunkEngineUsageBySize {
        ChunkEngineUsageBySize {
            chunk_size,
            allocated_size,
            reserved_size,
            ..Default::default()
        }
    }

    fn node_usage(samples: Vec<ChunkEngineUsageBySize>) -> StorageNodeChunkEngineUsage {
        StorageNodeChunkEngineUsage {
            disks: vec![ChunkEngineUsagePerDisk {
                usage_by_size: samples,
                ..Default::default()
            }],
            fetched_at: "2026-01-01 00:00:00".into(),
            last_error: None,
        }
    }

    #[test]
    fn aggregates_per_size_and_renders_three_rows() {
        let n1 = storage_node();
        let n2 = storage_node();
        let nodes = vec![(1u32, &n1), (2u32, &n2)];
        let usage = HashMap::from([
            (
                1,
                node_usage(vec![
                    sample(512 * 1024, 2 * 512 * 1024, 512 * 1024),
                    sample(4 * 1024 * 1024, 16 * 1024 * 1024, 4 * 1024 * 1024),
                ]),
            ),
            (
                2,
                node_usage(vec![
                    sample(512 * 1024, 512 * 1024, 0),
                    sample(4 * 1024 * 1024, 8 * 1024 * 1024, 0),
                ]),
            ),
        ]);

        let html = chunk_space_section(&nodes, &usage);
        assert!(html.contains("Chunk Space by Size"));
        assert!(html.contains("<td style=\"font-weight:600\">Allocated</td>"));
        assert!(html.contains("<td style=\"font-weight:600\">Reserved</td>"));
        assert!(html.contains("<td style=\"font-weight:600\">Used</td>"));

        // Smallest chunk size is the first column.
        assert!(html.find(">512.00 KiB</th>").unwrap() < html.find(">4.00 MiB</th>").unwrap());

        // 512 KiB: allocated 1.5 MiB, reserved 512 KiB, used 1 MiB.
        assert!(html.contains(r#"title="1572864 bytes">1.50 MiB</td>"#));
        assert!(html.contains(r#"title="524288 bytes">512.00 KiB</td>"#));
        assert!(html.contains(r#"title="1048576 bytes">1.00 MiB</td>"#));

        // 4 MiB: allocated 24 MiB, reserved 4 MiB, used 20 MiB.
        assert!(html.contains(r#"title="25165824 bytes">24.00 MiB</td>"#));
        assert!(html.contains(r#"title="4194304 bytes">4.00 MiB</td>"#));
        assert!(html.contains(r#"title="20971520 bytes">20.00 MiB</td>"#));
    }

    #[test]
    fn ignores_unallocated_sizes_and_nodes_outside_the_visible_list() {
        let visible = storage_node();
        let nodes = vec![(1u32, &visible)];
        let usage = HashMap::from([
            (
                1,
                node_usage(vec![
                    sample(64 * 1024 * 1024, 0, 0),
                    sample(1024 * 1024, 1024 * 1024, 1024 * 1024),
                ]),
            ),
            (2, node_usage(vec![sample(8 * 1024 * 1024, 1 << 40, 0)])),
        ]);

        let html = chunk_space_section(&nodes, &usage);
        assert!(!html.contains("64.00 MiB"));
        assert!(!html.contains("8.00 MiB"));
        assert!(html.contains(">1.00 MiB</th>"));
        // A fully reserved size currently holds no chunk data.
        assert!(html.contains(r#"title="0 bytes">0 B</td>"#));
    }

    #[test]
    fn renders_placeholder_without_samples() {
        let node = storage_node();
        let nodes = vec![(1u32, &node)];
        let html = chunk_space_section(&nodes, &HashMap::new());
        assert!(html.contains("No chunk engine usage data available yet."));
        assert!(!html.contains("<table>"));
    }
}
