use super::*;
use hf3fs_client::{
    AppInfo, ChainInfo, ChainTargetInfo, ChunkEngineUsagePerDisk, NodeInfo, PublicTargetState,
    ReleaseVersion, SpaceInfo, TargetInfo,
};

fn version(patch: u32) -> ReleaseVersion {
    ReleaseVersion {
        major_version: 1,
        minor_version: 1,
        build_time_in_seconds: (200101u64 << 32) | u64::from(patch),
        build_pipeline_id: 9,
        commit_hash_short: 0xabcdef12,
        ..Default::default()
    }
}

fn routing(versions: &[ReleaseVersion]) -> RoutingInfo {
    RoutingInfo {
        nodes: versions
            .iter()
            .enumerate()
            .map(|(id, version)| {
                (
                    id.to_string(),
                    NodeInfo {
                        app: AppInfo {
                            release_version: version.clone(),
                            ..Default::default()
                        },
                        node_type: NodeType::Storage,
                        status: NodeStatus::HeartbeatConnected,
                        ..Default::default()
                    },
                )
            })
            .collect(),
        ..Default::default()
    }
}

#[test]
fn newest_version_uses_numeric_date_branch_patch_and_build_order() {
    let old = version(9);
    let newer = [
        ReleaseVersion {
            build_time_in_seconds: 200102u64 << 32,
            ..old.clone()
        },
        ReleaseVersion {
            minor_version: 0,
            build_time_in_seconds: 200101u64 << 32,
            ..old.clone()
        },
        version(10),
        ReleaseVersion {
            build_pipeline_id: 10,
            ..old.clone()
        },
    ];
    for latest in newer {
        assert!(storage_version_key(&latest) > storage_version_key(&old));
        let summary = summarize_storage_versions(&routing(&[latest.clone(), old.clone()])).unwrap();
        assert_eq!(summary.version, components::format_release_version(&latest));
        assert_eq!((summary.latest_nodes, summary.total_nodes), (1, 2));
    }
}

#[test]
fn legacy_versions_use_numeric_fields_in_protocol_order() {
    let old = ReleaseVersion {
        major_version: 0,
        minor_version: 1,
        patch_version: 9,
        build_pipeline_id: 9,
        build_time_in_seconds: 100,
        commit_hash_short: 1,
    };
    for latest in [
        ReleaseVersion {
            minor_version: 2,
            patch_version: 0,
            ..old.clone()
        },
        ReleaseVersion {
            patch_version: 10,
            build_pipeline_id: 0,
            ..old.clone()
        },
        ReleaseVersion {
            build_pipeline_id: 10,
            build_time_in_seconds: 0,
            ..old.clone()
        },
        ReleaseVersion {
            build_time_in_seconds: 101,
            commit_hash_short: 0,
            ..old.clone()
        },
        ReleaseVersion {
            commit_hash_short: 2,
            ..old.clone()
        },
        version(0),
    ] {
        assert!(storage_version_key(&latest) > storage_version_key(&old));
    }
}

#[test]
fn storage_counts_distinguish_builds_and_include_failed_nodes() {
    let old = version(10);
    let rebuilt = ReleaseVersion {
        build_pipeline_id: 10,
        ..old.clone()
    };
    let latest = ReleaseVersion {
        commit_hash_short: 0xabcdef13,
        ..rebuilt.clone()
    };
    let mut info = routing(&[old, rebuilt, latest.clone(), latest.clone(), version(100)]);
    info.nodes.get_mut("2").unwrap().status = NodeStatus::HeartbeatFailed;
    info.nodes.get_mut("4").unwrap().node_type = NodeType::Mgmtd;
    let summary = summarize_storage_versions(&info).unwrap();
    assert_eq!(summary.version, components::format_release_version(&latest));
    assert_eq!((summary.latest_nodes, summary.total_nodes), (2, 4));
}

#[test]
fn dashboard_renders_green_consistent_yellow_mixed_and_neutral_no_data() {
    let cluster = ClusterInfo {
        name: "example".into(),
        endpoints: vec![],
        auth_token: String::new(),
        secondary_auth_token: String::new(),
        meta_token: String::new(),
        filter_nodes: Default::default(),
        is_test: false,
        chain_filter_prefix: String::new(),
        target_filter_prefix: String::new(),
    };
    let latest = version(10);
    let label = components::format_release_version(&latest);
    let mut info = routing(&[latest.clone(), latest.clone()]);
    let summary = build_summary(&cluster, Some(&info), None, None, None, None);
    let html = render_row("", &summary);
    assert!(html.contains(&format!(r#"class="badge green">{label}</span>"#)));
    assert!(!html.contains("(2/2)"));

    info.nodes.extend(
        routing(&[version(9)])
            .nodes
            .into_iter()
            .map(|(_, n)| ("old".into(), n)),
    );
    let html = render_row(
        "",
        &build_summary(&cluster, Some(&info), None, None, None, None),
    );
    assert!(html.contains(&format!(r#"class="badge yellow">{label} (2/3)</span>"#)));

    let empty = RoutingInfo::default();
    for info in [None, Some(&empty)] {
        let summary = build_summary(&cluster, info, None, None, None, None);
        assert!(summary.storage_version.is_none());
        assert!(render_row("", &summary).contains(r#"class="badge gray dash-ok">N/A</span>"#));
    }
}

#[test]
fn abnormal_states_render_as_stacked_full_label_badges() {
    // The badge keeps the original semantic colour, the full uppercase state
    // name and the count; the leading dot is drawn by CSS.
    let single = render_alerts("/c", "chains", &[("SYNCING".into(), 33)]);
    assert!(single.contains(r#"class="alert-badge yellow"#));
    assert!(single.contains(r#"<span class="alert-state">SYN</span>"#));
    assert!(single.contains(r#"<span class="alert-count">33</span>"#));
    assert!(single.contains(r#"title="SYNCING""#));
    assert!(single.contains(r#"aria-label="SYNCING: 33""#));
    assert!(single.contains("fe_status=SYNCING"));

    // Failures use the red semantic colour.
    let failure = render_alerts("/c", "targets", &[("OFFLINE".into(), 6)]);
    assert!(failure.contains(r#"class="alert-badge red"#));
    assert!(failure.contains(r#"<span class="alert-state">OFF</span>"#));

    // LASTSRV is a special OFFLINE: same red badge.
    let last_srv = render_alerts("/c", "targets", &[("LASTSRV".into(), 5)]);
    assert!(last_srv.contains(r#"class="alert-badge red"#));
    assert!(last_srv.contains(r#"<span class="alert-state">LAS</span>"#));
    assert!(last_srv.contains("fe_status=LASTSRV"));

    // Every state stays individually visible with its own colour and link.
    let mixed = render_alerts(
        "/c",
        "chains",
        &[
            ("UNAVAILABLE".into(), 11),
            ("SYNCING".into(), 17),
            ("PARTIAL".into(), 6),
        ],
    );
    assert_eq!(mixed.matches("class=\"alert-badge").count(), 3);
    assert_eq!(mixed.matches("alert-badge red").count(), 1);
    assert_eq!(mixed.matches("alert-badge yellow").count(), 2);
    for (state, abbrev) in [
        ("UNAVAILABLE", "UNA"),
        ("SYNCING", "SYN"),
        ("PARTIAL", "PAR"),
    ] {
        assert!(mixed.contains(&format!(r#"<span class="alert-state">{abbrev}</span>"#)));
        assert!(mixed.contains(&format!("fe_status={state}")));
    }

    // CRITICAL keeps its own orange semantic colour and a distinct abbreviation.
    let urgent = render_alerts("/c", "chains", &[("CRITICAL".into(), 4)]);
    assert!(urgent.contains(r#"class="alert-badge orange"#));
    assert!(urgent.contains(r#"<span class="alert-state">CRT</span>"#));
    assert!(urgent.contains("fe_status=CRITICAL"));

    // UNSERVICEABLE sits between the failure red and the urgent orange.
    let degraded = render_alerts("/c", "chains", &[("UNSERVICEABLE".into(), 2)]);
    assert!(degraded.contains(r#"class="alert-badge crimson"#));
    assert!(degraded.contains(r#"<span class="alert-state">UNS</span>"#));
    assert!(degraded.contains("fe_status=UNSERVICEABLE"));

    // Healthy entities have no badges at all.
    assert!(render_alerts("/c", "nodes", &[]).is_empty());
}

#[test]
fn critical_nodes_render_as_an_orange_capsule_with_the_count() {
    let row = render_row(
        "",
        &ClusterSummary {
            name: "demo".into(),
            has_info: true,
            storage_version: None,
            total_nodes: 10,
            node_abnormal: Vec::new(),
            critical_nodes: 3,
            syncing_nodes: 0,
            total_chains: 100,
            chain_abnormal: Vec::new(),
            total_targets: 50,
            target_abnormal: Vec::new(),
            total_capacity: 0,
            total_used: 0,
            disk_errors: DiskErrorSummary::default(),
            disk_status: DiskStatusCounts::default(),
            total_disks: 0,
            meta_config: None,
            media_kind: None,
        },
    );
    assert!(row.contains(r#"class="alert-badge orange""#));
    assert!(row.contains(r#"<span class="alert-state">CRT</span>"#));
    assert!(row.contains(r#"<span class="alert-count">3</span>"#));
    assert!(row.contains("nodes?fe_local_status=CRITICAL"));
}

#[test]
fn syncing_nodes_render_as_a_yellow_capsule_with_the_count() {
    let row = render_row(
        "",
        &ClusterSummary {
            name: "demo".into(),
            has_info: true,
            storage_version: None,
            total_nodes: 10,
            node_abnormal: Vec::new(),
            critical_nodes: 0,
            syncing_nodes: 2,
            total_chains: 100,
            chain_abnormal: Vec::new(),
            total_targets: 50,
            target_abnormal: Vec::new(),
            total_capacity: 0,
            total_used: 0,
            disk_errors: DiskErrorSummary::default(),
            disk_status: DiskStatusCounts::default(),
            total_disks: 0,
            meta_config: None,
            media_kind: None,
        },
    );
    assert!(row.contains(r#"class="alert-badge yellow""#));
    assert!(row.contains(r#"<span class="alert-state">SYN</span>"#));
    assert!(row.contains(r#"<span class="alert-count">2</span>"#));
    assert!(row.contains(r#"title="SYNCING nodes""#));
    assert!(row.contains("nodes?fe_local_status=SYNCING"));
}

#[test]
fn disk_status_counts_render_as_stacked_badges() {
    let row = render_row(
        "",
        &ClusterSummary {
            name: "demo".into(),
            has_info: true,
            storage_version: None,
            total_nodes: 10,
            node_abnormal: Vec::new(),
            critical_nodes: 0,
            syncing_nodes: 0,
            total_chains: 100,
            chain_abnormal: Vec::new(),
            total_targets: 50,
            target_abnormal: Vec::new(),
            total_capacity: 0,
            total_used: 0,
            disk_errors: DiskErrorSummary {
                reported_disks: 20,
                ..Default::default()
            },
            disk_status: DiskStatusCounts {
                damaged: 2,
                offline: 1,
                critical: 3,
                syncing: 4,
            },
            total_disks: 20,
            meta_config: None,
            media_kind: None,
        },
    );
    for (state, abbrev, color) in [
        ("DAMAGED", "DAM", "red"),
        ("OFFLINE", "OFF", "red"),
        ("CRITICAL", "CRT", "orange"),
        ("SYNCING", "SYN", "yellow"),
    ] {
        assert!(
            row.contains(&format!(r#"<span class="alert-state">{abbrev}</span>"#)),
            "missing {state} badge"
        );
        assert!(
            row.contains(&format!(r#"class="alert-badge {color}"#)),
            "missing {color} badge"
        );
        assert!(
            row.contains(&format!("storages?fe_local_status={state}")),
            "missing {state} filter link"
        );
    }
    assert!(row.contains(r#"<span class="alert-count">2</span>"#));
    assert!(row.contains(r#"<span class="alert-count">4</span>"#));
}

#[test]
fn target_state_order_ranks_lastsrv_above_offline() {
    let order: Vec<u8> = [
        "LASTSRV", "OFFLINE", "INVALID", "SYNCING", "WAITING", "SERVING",
    ]
    .iter()
    .map(|state| target_state_order(state))
    .collect();
    assert_eq!(order, vec![0, 1, 2, 3, 4, 5]);
}

#[test]
fn entity_cells_align_count_right_and_status_left() {
    // Missing routing info uses the neutral unknown dot inside the status area.
    assert!(unknown_marker().contains(r#"class="health-dot is-unknown"#));

    // The row is a two-column grid per entity: count first (right-aligned into
    // the flexible column) then a fixed-width left-aligned status area.
    let row = render_row(
        "",
        &ClusterSummary {
            name: "demo".into(),
            has_info: true,
            storage_version: None,
            total_nodes: 10,
            node_abnormal: vec![("HEARTBEAT_FAILED".into(), 2)],
            critical_nodes: 0,
            syncing_nodes: 0,
            total_chains: 100,
            chain_abnormal: vec![("UNAVAILABLE".into(), 1), ("SYNCING".into(), 3)],
            total_targets: 50,
            target_abnormal: vec![],
            total_capacity: 0,
            total_used: 0,
            disk_errors: DiskErrorSummary::default(),
            disk_status: DiskStatusCounts::default(),
            total_disks: 0,
            meta_config: None,
            media_kind: None,
        },
    );
    assert!(row.contains(r#"class="dash-status count-1""#)); // nodes: one state
    assert!(row.contains(r#"class="dash-status count-2""#)); // chains: two states
    let num = row.find("dash-num").expect("count present");
    let status = row.find("dash-status").expect("status area present");
    let badges = row.find("alert-badge").expect("badges present");
    assert!(
        num < status && status < badges,
        "num={num} status={status} badges={badges}"
    );
    // Healthy target column shows the check inside the status area, and no
    // coloured dot is used for abnormal entities (badges carry the status).
    assert!(row.contains(r#"class="health-ok""#));
    assert!(!row.contains("health-dot"));
}

#[test]
fn cluster_summary_uses_disk_media_majority_for_kind_icon() {
    let space = HashMap::from([(
        1u32,
        StorageNodeSpaceInfo {
            disks: vec![
                SpaceInfo {
                    media_type: hf3fs_client::DiskMediaType::HDD,
                    ..Default::default()
                },
                SpaceInfo {
                    media_type: hf3fs_client::DiskMediaType::HDD,
                    ..Default::default()
                },
                SpaceInfo {
                    media_type: hf3fs_client::DiskMediaType::SSD,
                    ..Default::default()
                },
            ],
            fetched_at: "now".into(),
            last_error: None,
        },
    )]);
    let summary = build_summary(&example_cluster(), None, None, None, Some(&space), None);
    assert_eq!(summary.media_kind, Some(hf3fs_client::DiskMediaType::HDD));
    let row = render_row("", &summary);
    assert!(
        row.contains("is-hdd"),
        "majority HDD must win over the name"
    );

    // Without media info the name heuristic still applies.
    let fallback = build_summary(&example_cluster(), None, None, None, None, None);
    assert_eq!(fallback.media_kind, None);
    assert!(render_row("", &fallback).contains("is-ssd"));
}

fn example_cluster() -> ClusterInfo {
    ClusterInfo {
        name: "example".into(),
        endpoints: vec![],
        auth_token: String::new(),
        secondary_auth_token: String::new(),
        meta_token: String::new(),
        filter_nodes: Default::default(),
        is_test: false,
        chain_filter_prefix: String::new(),
        target_filter_prefix: String::new(),
    }
}

fn allocator_snapshot(
    enabled: bool,
    low: Option<f64>,
    emergency: Option<f64>,
) -> crate::meta_config::MetaConfigSnapshot {
    crate::meta_config::MetaConfigSnapshot {
        thresholds: crate::meta_config::AllocatorThresholds {
            enabled,
            low,
            emergency,
        },
        config_version: 40,
        fetched_at: std::time::Instant::now(),
        last_error: None,
    }
}

#[test]
fn threshold_pct_trims_trailing_zeros() {
    assert_eq!(threshold_pct(0.80), "80%");
    assert_eq!(threshold_pct(0.95), "95%");
    assert_eq!(threshold_pct(0.8975), "89.75%");
    assert_eq!(threshold_pct(1.0), "100%");
}

#[test]
fn space_cell_renders_allocator_thresholds_as_third_line() {
    let info = routing(&[version(10)]);
    let snapshot = allocator_snapshot(true, Some(0.60), Some(0.85));
    let summary = build_summary(
        &example_cluster(),
        Some(&info),
        None,
        None,
        None,
        Some(&snapshot),
    );
    let html = render_row("", &summary);
    assert!(html.contains(r#"class="dash-space-thresholds""#));
    assert!(html.contains(r#"class="dash-threshold is-low""#));
    assert!(html.contains(r#"class="dash-threshold is-emergency""#));
    assert!(html.contains("low 60%"));
    assert!(html.contains("emerg 85%"));
    // The hover text names the config keys, their states and the rendered
    // config version.
    assert!(html.contains(
        "META config v40 · server.meta.balanced_chain_allocator: low_threshold 60% (LOW), emergency_threshold 85% (EMERGENCY)"
    ));
    // The new line follows the used-space line inside the Space cell.
    let used = html.find("used").expect("used line");
    let thresholds = html.find("dash-space-thresholds").expect("thresholds line");
    assert!(used < thresholds);
}

#[test]
fn space_cell_marks_disabled_allocator() {
    let info = routing(&[version(10)]);
    let snapshot = allocator_snapshot(false, None, None);
    let summary = build_summary(
        &example_cluster(),
        Some(&info),
        None,
        None,
        None,
        Some(&snapshot),
    );
    let html = render_row("", &summary);
    assert!(html.contains("chain allocator off"));
    assert!(html.contains(r#"class="dash-space-thresholds is-off""#));
    assert!(!html.contains(r#"class="dash-threshold is-"#));
}

#[test]
fn space_cell_omits_allocator_line_when_snapshot_is_unavailable() {
    let info = routing(&[version(10)]);
    let mut failed = allocator_snapshot(true, Some(0.60), Some(0.85));
    failed.last_error = Some("getConfig(META) failed".into());
    for snapshot in [None, Some(&failed)] {
        let summary = build_summary(&example_cluster(), Some(&info), None, None, None, snapshot);
        assert!(!render_row("", &summary).contains("dash-space-thresholds"));
    }

    // Without routing info the Space column stays N/A even with a cached
    // snapshot, matching the other capacity-derived cells.
    let snapshot = allocator_snapshot(true, Some(0.60), Some(0.85));
    let summary = build_summary(&example_cluster(), None, None, None, None, Some(&snapshot));
    assert!(!render_row("", &summary).contains("dash-space-thresholds"));
}

fn syncing_routing() -> RoutingInfo {
    let mut info = RoutingInfo::default();
    for (id, hostname) in [(2u32, "storage-2"), (4, "storage-4"), (5, "storage-5")] {
        info.nodes.insert(
            id.to_string(),
            NodeInfo {
                app: AppInfo {
                    hostname: hostname.into(),
                    ..Default::default()
                },
                node_type: NodeType::Storage,
                status: NodeStatus::HeartbeatConnected,
                ..Default::default()
            },
        );
    }
    let mut add_chain = |chain_id: u32, targets: &[(u64, PublicTargetState)]| {
        info.chains.insert(
            chain_id.to_string(),
            ChainInfo {
                chain_id,
                targets: targets
                    .iter()
                    .map(|&(target_id, public_state)| ChainTargetInfo {
                        target_id,
                        public_state,
                    })
                    .collect(),
                ..Default::default()
            },
        );
    };
    add_chain(
        101,
        &[
            (1011, PublicTargetState::Serving),
            (1012, PublicTargetState::Syncing),
        ],
    );
    add_chain(
        102,
        &[
            (1021, PublicTargetState::Serving),
            (1022, PublicTargetState::Syncing),
        ],
    );
    add_chain(
        103,
        &[
            (1031, PublicTargetState::Serving),
            (1032, PublicTargetState::Syncing),
        ],
    );
    add_chain(
        104,
        &[
            (1041, PublicTargetState::Serving),
            (1042, PublicTargetState::Syncing),
        ],
    );
    for (target_id, chain_id, node_id, disk_index, public_state, used_size) in [
        (
            1011u64,
            101u32,
            4u32,
            0u32,
            PublicTargetState::Serving,
            1000u64,
        ),
        (1012, 101, 2, 0, PublicTargetState::Syncing, 400),
        (1021, 102, 5, 0, PublicTargetState::Serving, 500),
        (1022, 102, 2, 1, PublicTargetState::Syncing, 250),
        // Disk 2/2 carries the last serving replica of chain 103 (critical) as
        // well as a syncing replica, so its merged status is CRITICAL.
        (1031, 103, 2, 2, PublicTargetState::Serving, 100),
        (1032, 103, 2, 2, PublicTargetState::Syncing, 50),
        // Disk 2/3 has the chunk-engine disk-error flag, so its merged status is
        // DAMAGED.
        (1041, 104, 5, 0, PublicTargetState::Serving, 1000),
        (1042, 104, 2, 3, PublicTargetState::Syncing, 500),
    ] {
        info.targets.insert(
            target_id.to_string(),
            TargetInfo {
                target_id,
                public_state,
                chain_id,
                node_id: Some(node_id),
                disk_index: Some(disk_index),
                used_size,
                ..Default::default()
            },
        );
    }
    info
}

fn syncing_space() -> HashMap<u32, StorageNodeSpaceInfo> {
    HashMap::from([(
        2u32,
        StorageNodeSpaceInfo {
            disks: vec![SpaceInfo {
                path: "/data/disk0".into(),
                capacity: 100,
                free: 10,
                manufacturer: "MODEL-SSD-A".into(),
                firmware: "FW1".into(),
                ..Default::default()
            }],
            fetched_at: "now".into(),
            last_error: None,
        },
    )])
}

fn syncing_usage() -> HashMap<u32, StorageNodeChunkEngineUsage> {
    HashMap::from([(
        2u32,
        StorageNodeChunkEngineUsage {
            disks: vec![
                ChunkEngineUsagePerDisk {
                    disk_index: 1,
                    disk_path: "/data/disk1".into(),
                    ..Default::default()
                },
                ChunkEngineUsagePerDisk {
                    disk_index: 3,
                    disk_path: "/data/disk3".into(),
                    disk_error: true,
                    ..Default::default()
                },
            ],
            fetched_at: "now".into(),
            last_error: None,
        },
    )])
}

fn dashboard_context(base_path: &'static str) -> LayoutContext<'static> {
    LayoutContext {
        title: "Dashboard",
        active_page: "dashboard",
        cluster_name: None,
        clusters: &[],
        sso_enabled: false,
        sso_user: None,
        routing_status: None,
        current_path: "/dashboard",
        show_cluster_selector: true,
        base_path,
        cluster_prefix: "",
        default_cluster_prefix: "",
        topbar_extra: None,
    }
}

fn embedded_syncing_table(html: &str) -> serde_json::Value {
    let json = html
        .split_once("window.__CT_SYNCING_DISKS__=")
        .expect("missing syncing table script")
        .1
        .split_once(";</script>")
        .expect("unterminated syncing table script")
        .0;
    serde_json::from_str(json).expect("syncing table json")
}

#[test]
fn syncing_disks_collect_only_syncing_merged_status_with_progress_and_path_fallback() {
    let info = syncing_routing();
    let health = crate::chain_health::ChainHealth::from_routing_info(&info);
    let space = syncing_space();
    let usage = syncing_usage();
    let rows = build_syncing_disks(
        &example_cluster(),
        Some(&health),
        Some(&usage),
        Some(&space),
    );
    // Disk 2/2 is CRITICAL and disk 2/3 is DAMAGED, so only the two plain
    // SYNCING disks remain, ordered least recovered first.
    assert_eq!(rows.len(), 2);
    assert_eq!(rows[0].node_id, 2);
    assert_eq!(rows[0].disk_index, 0);
    assert_eq!(rows[0].cluster, "example");
    assert_eq!(rows[0].path, "/data/disk0");
    assert_eq!(rows[0].capacity, Some(100));
    assert_eq!(rows[0].free, Some(10));
    assert_eq!(rows[0].usage_pct, Some(90.0));
    assert_eq!(rows[0].progress, Some(40.0));
    assert_eq!(rows[0].manufacturer, "MODEL-SSD-A");
    assert_eq!(rows[0].firmware, "FW1");
    assert_eq!(rows[1].disk_index, 1);
    assert_eq!(rows[1].path, "/data/disk1");
    assert_eq!(rows[1].capacity, None);
    assert_eq!(rows[1].free, None);
    assert_eq!(rows[1].usage_pct, None);
    assert_eq!(rows[1].progress, Some(50.0));
    assert_eq!(rows[1].manufacturer, "-");
    assert_eq!(rows[1].firmware, "-");

    // Missing routing info produces no rows.
    assert!(build_syncing_disks(&example_cluster(), None, None, None).is_empty());
}

#[test]
fn dashboard_renders_cross_cluster_syncing_disks_table() {
    let disks = vec![
        SyncingDisk {
            cluster: "beta".into(),
            node_id: 9,
            disk_index: 3,
            path: "-".into(),
            capacity: None,
            free: None,
            usage_pct: None,
            progress: Some(75.5),
            media_type: hf3fs_client::DiskMediaType::Unknown,
            manufacturer: "-".into(),
            firmware: "-".into(),
        },
        SyncingDisk {
            cluster: "alpha".into(),
            node_id: 2,
            disk_index: 0,
            path: "/data/disk0".into(),
            capacity: Some(100),
            free: Some(25),
            usage_pct: Some(75.0),
            progress: Some(25.0),
            media_type: hf3fs_client::DiskMediaType::SSD,
            manufacturer: "MODEL-SSD-A".into(),
            firmware: "FW1".into(),
        },
    ];
    let html = page(&dashboard_context("/webui"), &[], &disks, "prod");
    assert!(html.contains("<h3>Syncing disks</h3>"));
    assert!(html.contains("2 syncing disks"));
    assert!(html.contains(r#"<div id="ct-syncing-disks" class="ct-root">"#));

    let table = embedded_syncing_table(&html);
    let columns = table["columns"].as_array().expect("columns");
    let column = |key: &str| {
        columns
            .iter()
            .find(|column| column["key"] == key)
            .unwrap_or_else(|| panic!("missing column {key}"))
    };
    let keys: Vec<&str> = columns
        .iter()
        .map(|column| column["key"].as_str().expect("key"))
        .collect();
    assert_eq!(
        keys,
        vec![
            "cluster",
            "node_id",
            "disk_index",
            "path",
            "capacity",
            "free",
            "usage_pct",
            "local_status",
            "manufacturer",
            "firmware",
        ]
    );
    assert_eq!(column("cluster")["type"], "link");
    assert_eq!(column("cluster")["href_field"], "cluster_url");
    assert_eq!(column("node_id")["type"], "link");
    assert_eq!(column("node_id")["entity"], "nodes");
    assert_eq!(column("node_id")["prefix_field"], "cluster_prefix");
    assert_eq!(column("disk_index")["type"], "disklink");
    assert_eq!(column("disk_index")["prefix_field"], "cluster_prefix");
    assert_eq!(column("manufacturer")["media_key"], "media_type");
    assert_eq!(column("local_status")["type"], "enum");
    assert_eq!(
        column("local_status")["progress_key"],
        "local_status_progress"
    );

    let rows = table["rows"].as_array().expect("rows");
    assert_eq!(rows.len(), 2);
    // With no summaries both clusters are unknown, so they sort by cluster
    // name after the known ones and carry a base-path-aware prefix.
    assert_eq!(rows[0]["cluster"], "alpha");
    assert_eq!(rows[0]["cluster_prefix"], "/webui/alpha");
    assert_eq!(
        rows[0]["cluster_url"],
        "/webui/alpha/storages?fe_local_status=SYNCING"
    );
    assert_eq!(rows[0]["local_status"], "SYNCING");
    assert_eq!(rows[0]["local_status_progress"], serde_json::json!(25.0));
    assert_eq!(rows[0]["media_type"], "SSD");
    assert_eq!(rows[0]["path"], serde_json::json!("/data/disk0"));
    assert_eq!(rows[0]["capacity"], serde_json::json!(100));
    assert_eq!(rows[0]["free"], serde_json::json!(25));
    assert_eq!(rows[0]["usage_pct"], serde_json::json!(75.0));
    assert_eq!(rows[0]["manufacturer"], "MODEL-SSD-A");
    assert_eq!(rows[0]["firmware"], "FW1");
    assert_eq!(rows[1]["cluster"], "beta");
    assert_eq!(rows[1]["cluster_prefix"], "/webui/beta");
    assert_eq!(
        rows[1]["cluster_url"],
        "/webui/beta/storages?fe_local_status=SYNCING"
    );
    assert_eq!(rows[1]["local_status_progress"], serde_json::json!(75.5));
    assert_eq!(rows[1]["media_type"], "UNKNOWN");
    assert_eq!(rows[1]["path"], "-");
    assert_eq!(rows[1]["capacity"], serde_json::Value::Null);
    assert_eq!(rows[1]["usage_pct"], serde_json::Value::Null);
}

#[test]
fn dashboard_omits_syncing_disks_section_when_no_disk_is_syncing() {
    let html = page(&dashboard_context(""), &[], &[], "test");
    assert!(!html.contains("<h3>Syncing disks</h3>"));
    assert!(!html.contains("window.__CT_SYNCING_DISKS__"));
    assert!(!html.contains("ct-syncing-disks"));
}

fn cluster_summary_named(name: &str) -> ClusterSummary {
    ClusterSummary {
        name: name.into(),
        has_info: true,
        storage_version: None,
        total_nodes: 0,
        node_abnormal: Vec::new(),
        critical_nodes: 0,
        syncing_nodes: 0,
        total_chains: 0,
        chain_abnormal: Vec::new(),
        total_targets: 0,
        target_abnormal: Vec::new(),
        total_capacity: 0,
        total_used: 0,
        disk_errors: DiskErrorSummary::default(),
        disk_status: DiskStatusCounts::default(),
        total_disks: 0,
        meta_config: None,
        media_kind: None,
    }
}

fn syncing_disk(cluster: &str, node_id: u32, disk_index: u32, progress: f64) -> SyncingDisk {
    SyncingDisk {
        cluster: cluster.into(),
        node_id,
        disk_index,
        path: "-".into(),
        capacity: None,
        free: None,
        usage_pct: None,
        progress: Some(progress),
        media_type: DiskMediaType::Unknown,
        manufacturer: "-".into(),
        firmware: "-".into(),
    }
}

#[test]
fn syncing_disks_follow_configured_cluster_order_then_progress() {
    // Configured order puts "zeta" before "alpha" even though "alpha" sorts
    // first alphabetically and has lower (more urgent) progress values.
    let summaries = vec![
        cluster_summary_named("zeta"),
        cluster_summary_named("alpha"),
    ];
    let disks = vec![
        syncing_disk("omega", 1, 0, 1.0),
        syncing_disk("zeta", 4, 1, 60.0),
        syncing_disk("zeta", 3, 0, 80.0),
        syncing_disk("zeta", 4, 0, 60.0),
        syncing_disk("zeta", 2, 9, 80.0),
        syncing_disk("zeta", 2, 3, 80.0),
        syncing_disk("alpha", 1, 0, 5.0),
        syncing_disk("beta", 1, 0, 50.0),
    ];
    let html = page(&dashboard_context(""), &summaries, &disks, "prod");
    let table = embedded_syncing_table(&html);
    let order: Vec<(String, u64, u64)> = table["rows"]
        .as_array()
        .expect("rows")
        .iter()
        .map(|row| {
            (
                row["cluster"].as_str().expect("cluster").to_string(),
                row["node_id"].as_u64().expect("node_id"),
                row["disk_index"].as_u64().expect("disk_index"),
            )
        })
        .collect();
    assert_eq!(
        order,
        vec![
            // Known clusters follow configured order; within zeta rows sort by
            // progress, node_id, then disk_index.
            ("zeta".into(), 4, 0),
            ("zeta".into(), 4, 1),
            ("zeta".into(), 2, 3),
            ("zeta".into(), 2, 9),
            ("zeta".into(), 3, 0),
            ("alpha".into(), 1, 0),
            // Unknown clusters go after known ones, ordered by name rather
            // than progress ("beta" before "omega" despite higher progress).
            ("beta".into(), 1, 0),
            ("omega".into(), 1, 0),
        ]
    );
}

#[test]
fn syncing_table_script_escapes_html_sequences() {
    let disks = vec![SyncingDisk {
        cluster: "c<!--<script>".into(),
        node_id: 1,
        disk_index: 0,
        path: "</script><!--".into(),
        capacity: None,
        free: None,
        usage_pct: None,
        progress: None,
        media_type: DiskMediaType::HDD,
        manufacturer: "a</script><b>".into(),
        firmware: "&amp;".into(),
    }];
    let html = render_syncing_disks_section(&dashboard_context(""), &disks, &[]);
    assert!(!html.contains("<!--"));
    assert!(!html.contains("a</script>"));
    assert!(!html.contains("&amp;"));
    let table = embedded_syncing_table(&html);
    assert_eq!(table["rows"][0]["cluster"], "c<!--<script>");
    assert_eq!(table["rows"][0]["media_type"], "HDD");
    assert_eq!(table["rows"][0]["manufacturer"], "a</script><b>");
    assert_eq!(table["rows"][0]["firmware"], "&amp;");
    assert_eq!(table["rows"][0]["path"], "</script><!--");
}
