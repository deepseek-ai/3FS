//! Prometheus text exposition (`GET /api/v1/metrics`) of cached cluster health.
//!
//! The handler is mounted on the `/api/v1` router so it inherits the same
//! authentication as the JSON API (SSO session cookie or `Authorization:
//! Bearer` static/PAT token). It reads only [`cluster_overview`] data already
//! in memory and never issues live RPCs to mgmtd.

use std::collections::HashMap;
use std::sync::Arc;

use axum::extract::{Query, State};
use axum::http::{header, StatusCode};
use axum::response::{IntoResponse, Response};

use crate::context::WrappedState;

use super::global::{
    cluster_overview, ChainCounts, ClusterOverview, DiskErrorCounts, NodeCounts, StorageSummary,
    TargetCounts,
};
use super::schemas::{ErrorBody, RoutingStatus};
use super::{ApiError, ApiResult};

/// Prometheus text exposition format 0.0.4.
const PROMETHEUS_CONTENT_TYPE: &str = "text/plain; version=0.0.4; charset=utf-8";

/// Metric families in exposition order: `# HELP` / `# TYPE` once each, then
/// samples sorted by label set.
const METRIC_FAMILIES: &[(&str, &str)] = &[
    ("hf3fs_webui_info", "3FS WebUI process information."),
    (
        "hf3fs_webui_clusters_configured",
        "Number of clusters configured in this WebUI deployment.",
    ),
    (
        "hf3fs_cluster_routing_version",
        "Cached mgmtd routing-info version of the cluster.",
    ),
    (
        "hf3fs_cluster_routing_stale",
        "1 if the cached routing-info snapshot is stale or missing, 0 if fresh.",
    ),
    (
        "hf3fs_cluster_nodes_total",
        "Number of nodes in the cached routing-info snapshot.",
    ),
    (
        "hf3fs_cluster_nodes_abnormal",
        "Number of nodes not in PRIMARY_MGMTD or HEARTBEAT_CONNECTED.",
    ),
    (
        "hf3fs_cluster_nodes_critical",
        "Number of nodes in the derived CRITICAL resource state.",
    ),
    (
        "hf3fs_cluster_nodes_syncing",
        "Number of nodes whose derived local status is SYNCING.",
    ),
    (
        "hf3fs_cluster_nodes_by_status",
        "Number of nodes with the given mgmtd node status.",
    ),
    (
        "hf3fs_cluster_chains_total",
        "Number of chains in the cached routing-info snapshot.",
    ),
    (
        "hf3fs_cluster_chains_abnormal",
        "Number of chains not in SERVING status.",
    ),
    (
        "hf3fs_cluster_chains_by_status",
        "Number of chains with the given derived chain status.",
    ),
    (
        "hf3fs_cluster_targets_total",
        "Number of targets in the cached routing-info snapshot.",
    ),
    (
        "hf3fs_cluster_targets_abnormal",
        "Number of targets not in SERVING public state.",
    ),
    (
        "hf3fs_cluster_targets_by_state",
        "Number of targets with the given public state.",
    ),
    (
        "hf3fs_cluster_storage_nodes",
        "Number of storage nodes in the cached routing-info snapshot.",
    ),
    (
        "hf3fs_cluster_storage_capacity_bytes",
        "Sum of storage capacity reported by cached spaceInfo samples.",
    ),
    (
        "hf3fs_cluster_storage_free_bytes",
        "Sum of free bytes reported by cached spaceInfo samples.",
    ),
    (
        "hf3fs_cluster_storage_used_bytes",
        "Sum of target usedSize reported by mgmtd.",
    ),
    (
        "hf3fs_cluster_storage_usage_percent",
        "Storage usage as a percentage of capacity (0 when capacity is 0).",
    ),
    (
        "hf3fs_cluster_disk_errors_failed_disks",
        "Number of disks with I/O failures in cached chunk-engine reports.",
    ),
    (
        "hf3fs_cluster_disk_errors_reported_disks",
        "Number of disks covered by cached chunk-engine reports.",
    ),
    (
        "hf3fs_cluster_disk_errors_stale_nodes",
        "Number of storage nodes with stale chunk-engine reports.",
    ),
    (
        "hf3fs_cluster_disk_errors_unavailable_nodes",
        "Number of storage nodes with unavailable chunk-engine reports.",
    ),
];

#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
struct Sample {
    labels: Vec<(String, String)>,
    value: String,
}

/// Escape `\`, `"` and newlines in a Prometheus label value.
fn escape_label_value(value: &str) -> String {
    let mut escaped = String::with_capacity(value.len());
    for ch in value.chars() {
        match ch {
            '\\' => escaped.push_str("\\\\"),
            '"' => escaped.push_str("\\\""),
            '\n' => escaped.push_str("\\n"),
            _ => escaped.push(ch),
        }
    }
    escaped
}

/// Format a finite gauge as a compact decimal without scientific notation.
fn format_float(value: f64) -> String {
    if value.is_nan() {
        return "NaN".to_string();
    }
    if value.is_infinite() {
        return if value.is_sign_positive() {
            "+Inf".to_string()
        } else {
            "-Inf".to_string()
        };
    }
    let formatted = format!("{value:.10}");
    let trimmed = formatted.trim_end_matches('0').trim_end_matches('.');
    if trimmed.is_empty() || trimmed == "-" {
        "0".to_string()
    } else {
        trimmed.to_string()
    }
}

fn sample(labels: Vec<(&str, &str)>, value: impl ToString) -> Sample {
    Sample {
        labels: labels
            .into_iter()
            .map(|(key, value)| (key.to_string(), value.to_string()))
            .collect(),
        value: value.to_string(),
    }
}

fn cluster_sample(cluster: &str, value: impl ToString) -> Sample {
    sample(vec![("cluster", cluster)], value)
}

/// Restrict overviews to `?cluster=<name>` when that query parameter is set.
///
/// Unknown names yield the same `404` as other cluster-scoped endpoints.
fn select_overviews<'a>(
    overviews: &'a [ClusterOverview],
    cluster: Option<&str>,
) -> Result<Vec<&'a ClusterOverview>, ApiError> {
    match cluster.map(str::trim).filter(|name| !name.is_empty()) {
        None => Ok(overviews.iter().collect()),
        Some(name) => {
            let selected: Vec<_> = overviews
                .iter()
                .filter(|overview| overview.cluster == name)
                .collect();
            if selected.is_empty() {
                Err(ApiError::not_found(format!("cluster '{name}' not found")))
            } else {
                Ok(selected)
            }
        }
    }
}

/// Render Prometheus text exposition 0.0.4 from cached cluster overviews.
///
/// `clusters_configured` is the number of clusters in `config.toml` and is
/// independent of `?cluster=` filtering. `hf3fs_cluster_routing_version` is
/// emitted only when `routing` is `Some`. Families are written in a fixed
/// order with samples sorted by label set.
fn render_prometheus(
    version: &str,
    clusters_configured: usize,
    overviews: &[&ClusterOverview],
) -> String {
    let mut families: Vec<Vec<Sample>> = METRIC_FAMILIES.iter().map(|_| Vec::new()).collect();
    let mut push = |name: &str, row: Sample| {
        let index = METRIC_FAMILIES
            .iter()
            .position(|(metric, _)| *metric == name)
            .expect("metric family is registered");
        families[index].push(row);
    };

    push("hf3fs_webui_info", sample(vec![("version", version)], 1u64));
    push(
        "hf3fs_webui_clusters_configured",
        sample(Vec::new(), clusters_configured),
    );

    let mut ordered: Vec<&ClusterOverview> = overviews.to_vec();
    ordered.sort_by(|left, right| left.cluster.cmp(&right.cluster));

    for overview in ordered {
        let cluster = overview.cluster.as_str();
        if let Some(routing) = &overview.routing {
            push(
                "hf3fs_cluster_routing_version",
                cluster_sample(cluster, routing.version),
            );
            push(
                "hf3fs_cluster_routing_stale",
                cluster_sample(cluster, u64::from(routing.stale)),
            );
        } else {
            push("hf3fs_cluster_routing_stale", cluster_sample(cluster, 1u64));
        }

        push(
            "hf3fs_cluster_nodes_total",
            cluster_sample(cluster, overview.nodes.total),
        );
        push(
            "hf3fs_cluster_nodes_abnormal",
            cluster_sample(cluster, overview.nodes.abnormal),
        );
        push(
            "hf3fs_cluster_nodes_critical",
            cluster_sample(cluster, overview.nodes.critical),
        );
        push(
            "hf3fs_cluster_nodes_syncing",
            cluster_sample(cluster, overview.nodes.syncing),
        );
        for (status, count) in &overview.nodes.status_counts {
            push(
                "hf3fs_cluster_nodes_by_status",
                sample(vec![("cluster", cluster), ("status", status)], *count),
            );
        }

        push(
            "hf3fs_cluster_chains_total",
            cluster_sample(cluster, overview.chains.total),
        );
        push(
            "hf3fs_cluster_chains_abnormal",
            cluster_sample(cluster, overview.chains.abnormal),
        );
        for (status, count) in &overview.chains.status_counts {
            push(
                "hf3fs_cluster_chains_by_status",
                sample(vec![("cluster", cluster), ("status", status)], *count),
            );
        }

        push(
            "hf3fs_cluster_targets_total",
            cluster_sample(cluster, overview.targets.total),
        );
        push(
            "hf3fs_cluster_targets_abnormal",
            cluster_sample(cluster, overview.targets.abnormal),
        );
        for (state, count) in &overview.targets.public_state_counts {
            push(
                "hf3fs_cluster_targets_by_state",
                sample(vec![("cluster", cluster), ("state", state)], *count),
            );
        }

        push(
            "hf3fs_cluster_storage_nodes",
            cluster_sample(cluster, overview.storage.node_count),
        );
        push(
            "hf3fs_cluster_storage_capacity_bytes",
            cluster_sample(cluster, overview.storage.total_capacity_bytes),
        );
        push(
            "hf3fs_cluster_storage_free_bytes",
            cluster_sample(cluster, overview.storage.total_free_bytes),
        );
        push(
            "hf3fs_cluster_storage_used_bytes",
            cluster_sample(cluster, overview.storage.total_used_bytes),
        );
        push(
            "hf3fs_cluster_storage_usage_percent",
            cluster_sample(cluster, format_float(overview.storage.usage_pct)),
        );

        push(
            "hf3fs_cluster_disk_errors_failed_disks",
            cluster_sample(cluster, overview.disk_errors.failed_disks),
        );
        push(
            "hf3fs_cluster_disk_errors_reported_disks",
            cluster_sample(cluster, overview.disk_errors.reported_disks),
        );
        push(
            "hf3fs_cluster_disk_errors_stale_nodes",
            cluster_sample(cluster, overview.disk_errors.stale_nodes),
        );
        push(
            "hf3fs_cluster_disk_errors_unavailable_nodes",
            cluster_sample(cluster, overview.disk_errors.unavailable_nodes),
        );
    }

    let mut body = String::new();
    for ((name, help), mut samples) in METRIC_FAMILIES.iter().zip(families) {
        samples.sort();
        body.push_str("# HELP ");
        body.push_str(name);
        body.push(' ');
        body.push_str(help);
        body.push('\n');
        body.push_str("# TYPE ");
        body.push_str(name);
        body.push_str(" gauge\n");
        for row in samples {
            body.push_str(name);
            if !row.labels.is_empty() {
                body.push('{');
                for (index, (key, value)) in row.labels.iter().enumerate() {
                    if index > 0 {
                        body.push(',');
                    }
                    body.push_str(key);
                    body.push_str("=\"");
                    body.push_str(&escape_label_value(value));
                    body.push('"');
                }
                body.push('}');
            }
            body.push(' ');
            body.push_str(&row.value);
            body.push('\n');
        }
    }
    body
}

fn prometheus_response(body: String) -> Response {
    (
        StatusCode::OK,
        [
            (header::CONTENT_TYPE, PROMETHEUS_CONTENT_TYPE),
            (header::CACHE_CONTROL, "no-store"),
        ],
        body,
    )
        .into_response()
}

/// `GET /api/v1/metrics` — Prometheus text exposition of cached cluster health.
#[utoipa::path(
    get,
    path = "/api/v1/metrics",
    tag = "Global",
    summary = "Prometheus metrics of cached cluster health",
    description = "Prometheus text exposition format 0.0.4 of the same cached cluster health as `GET /api/v1/clusters`. Reads only the WebUI cache and never issues live mgmtd RPCs. Pass `cluster` to restrict output to one configured cluster.",
    params(
        ("cluster" = Option<String>, Query, description = "Restrict output to this configured cluster name. Unknown names return 404."),
    ),
    responses(
        (status = 200, description = "Prometheus text exposition format 0.0.4.", content_type = "text/plain; version=0.0.4; charset=utf-8"),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
    )
)]
pub async fn metrics(
    State(state): State<Arc<WrappedState>>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let clusters = state.app.list_clusters().await;
    let configured = clusters.len();
    let overviews: Vec<ClusterOverview> = {
        let cache = state.app.caches.read().await;
        clusters
            .iter()
            .map(|cluster| cluster_overview(cluster, cache.get(&cluster.name)))
            .collect()
    };
    let selected = select_overviews(&overviews, query.get("cluster").map(String::as_str))?;
    Ok(prometheus_response(render_prometheus(
        env!("CARGO_PKG_VERSION"),
        configured,
        &selected,
    )))
}

/// `/api/v1` routes of this module, collected into the OpenAPI document by
/// `utoipa-axum`.
pub fn routes() -> utoipa_axum::router::OpenApiRouter<std::sync::Arc<crate::context::WrappedState>>
{
    use utoipa_axum::routes;
    utoipa_axum::router::OpenApiRouter::new().routes(routes!(metrics))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::state::ClusterInfo;
    use std::collections::BTreeMap;

    fn cluster_info(name: &str) -> ClusterInfo {
        ClusterInfo {
            name: name.to_string(),
            endpoints: Vec::new(),
            auth_token: String::new(),
            secondary_auth_token: String::new(),
            meta_token: String::new(),
            filter_nodes: BTreeMap::new(),
            is_test: false,
            chain_filter_prefix: String::new(),
            target_filter_prefix: String::new(),
        }
    }

    fn empty_counts() -> (
        NodeCounts,
        ChainCounts,
        TargetCounts,
        StorageSummary,
        DiskErrorCounts,
    ) {
        (
            NodeCounts {
                total: 0,
                status_counts: BTreeMap::new(),
                abnormal: 0,
                critical: 0,
                syncing: 0,
            },
            ChainCounts {
                total: 0,
                status_counts: BTreeMap::new(),
                abnormal: 0,
            },
            TargetCounts {
                total: 0,
                public_state_counts: BTreeMap::new(),
                abnormal: 0,
            },
            StorageSummary {
                node_count: 0,
                total_capacity_bytes: 0,
                total_free_bytes: 0,
                total_used_bytes: 0,
                usage_pct: 0.0,
                storage_version: None,
            },
            DiskErrorCounts {
                failed_disks: 0,
                reported_disks: 0,
                current_nodes: 0,
                stale_nodes: 0,
                unavailable_nodes: 0,
            },
        )
    }

    fn overview_without_routing(name: &str) -> ClusterOverview {
        let (nodes, chains, targets, storage, disk_errors) = empty_counts();
        ClusterOverview {
            cluster: name.to_string(),
            is_test: false,
            routing: None,
            nodes,
            chains,
            targets,
            storage,
            disk_errors,
        }
    }

    fn populated_overview(name: &str) -> ClusterOverview {
        ClusterOverview {
            cluster: name.to_string(),
            is_test: false,
            routing: Some(RoutingStatus {
                version: 42,
                version_since: "2026-01-01 00:00:00".into(),
                last_success_at: "2026-01-01 00:00:00".into(),
                last_attempt_at: "2026-01-01 00:00:00".into(),
                last_error: None,
                stale: false,
                age_seconds: Some(1),
                available: true,
                bootstrapping: false,
            }),
            nodes: NodeCounts {
                total: 3,
                status_counts: BTreeMap::from([
                    ("HEARTBEAT_CONNECTED".into(), 2),
                    ("HEARTBEAT_FAILED".into(), 1),
                ]),
                abnormal: 1,
                critical: 1,
                syncing: 0,
            },
            chains: ChainCounts {
                total: 4,
                status_counts: BTreeMap::from([("SERVING".into(), 3), ("SYNCING".into(), 1)]),
                abnormal: 1,
            },
            targets: TargetCounts {
                total: 5,
                public_state_counts: BTreeMap::from([("SERVING".into(), 4), ("SYNCING".into(), 1)]),
                abnormal: 1,
            },
            storage: StorageSummary {
                node_count: 2,
                total_capacity_bytes: 1000,
                total_free_bytes: 400,
                total_used_bytes: 250,
                usage_pct: 25.0,
                storage_version: None,
            },
            disk_errors: DiskErrorCounts {
                failed_disks: 1,
                reported_disks: 8,
                current_nodes: 2,
                stale_nodes: 1,
                unavailable_nodes: 0,
            },
        }
    }

    fn family_names() -> Vec<&'static str> {
        METRIC_FAMILIES.iter().map(|(name, _)| *name).collect()
    }

    #[test]
    fn label_values_escape_quotes_backslashes_and_newlines() {
        assert_eq!(escape_label_value("plain"), "plain");
        assert_eq!(escape_label_value(r#"a"b"#), r#"a\"b"#);
        assert_eq!(escape_label_value(r#"a\b"#), r#"a\\b"#);
        assert_eq!(escape_label_value("line\nbreak"), r#"line\nbreak"#);
        assert_eq!(escape_label_value("mix\\\"\nend"), r#"mix\\\"\nend"#);
        // Combined cluster name is escaped in the rendered line.
        let mut overview = overview_without_routing("prod\"a\\b\nc");
        overview.nodes.total = 1;
        let text = render_prometheus("1.0.0", 1, &[&overview]);
        assert!(text.contains(r#"hf3fs_cluster_nodes_total{cluster="prod\"a\\b\nc"} 1"#));
    }

    #[test]
    fn empty_cluster_list_emits_process_gauges_and_family_headers() {
        let text = render_prometheus("0.3.5", 0, &[]);
        let expected = concat!(
            "# HELP hf3fs_webui_info 3FS WebUI process information.\n",
            "# TYPE hf3fs_webui_info gauge\n",
            "hf3fs_webui_info{version=\"0.3.5\"} 1\n",
            "# HELP hf3fs_webui_clusters_configured Number of clusters configured in this WebUI deployment.\n",
            "# TYPE hf3fs_webui_clusters_configured gauge\n",
            "hf3fs_webui_clusters_configured 0\n",
            "# HELP hf3fs_cluster_routing_version Cached mgmtd routing-info version of the cluster.\n",
            "# TYPE hf3fs_cluster_routing_version gauge\n",
            "# HELP hf3fs_cluster_routing_stale 1 if the cached routing-info snapshot is stale or missing, 0 if fresh.\n",
            "# TYPE hf3fs_cluster_routing_stale gauge\n",
            "# HELP hf3fs_cluster_nodes_total Number of nodes in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_nodes_total gauge\n",
            "# HELP hf3fs_cluster_nodes_abnormal Number of nodes not in PRIMARY_MGMTD or HEARTBEAT_CONNECTED.\n",
            "# TYPE hf3fs_cluster_nodes_abnormal gauge\n",
            "# HELP hf3fs_cluster_nodes_critical Number of nodes in the derived CRITICAL resource state.\n",
            "# TYPE hf3fs_cluster_nodes_critical gauge\n",
            "# HELP hf3fs_cluster_nodes_syncing Number of nodes whose derived local status is SYNCING.\n",
            "# TYPE hf3fs_cluster_nodes_syncing gauge\n",
            "# HELP hf3fs_cluster_nodes_by_status Number of nodes with the given mgmtd node status.\n",
            "# TYPE hf3fs_cluster_nodes_by_status gauge\n",
            "# HELP hf3fs_cluster_chains_total Number of chains in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_chains_total gauge\n",
            "# HELP hf3fs_cluster_chains_abnormal Number of chains not in SERVING status.\n",
            "# TYPE hf3fs_cluster_chains_abnormal gauge\n",
            "# HELP hf3fs_cluster_chains_by_status Number of chains with the given derived chain status.\n",
            "# TYPE hf3fs_cluster_chains_by_status gauge\n",
            "# HELP hf3fs_cluster_targets_total Number of targets in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_targets_total gauge\n",
            "# HELP hf3fs_cluster_targets_abnormal Number of targets not in SERVING public state.\n",
            "# TYPE hf3fs_cluster_targets_abnormal gauge\n",
            "# HELP hf3fs_cluster_targets_by_state Number of targets with the given public state.\n",
            "# TYPE hf3fs_cluster_targets_by_state gauge\n",
            "# HELP hf3fs_cluster_storage_nodes Number of storage nodes in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_storage_nodes gauge\n",
            "# HELP hf3fs_cluster_storage_capacity_bytes Sum of storage capacity reported by cached spaceInfo samples.\n",
            "# TYPE hf3fs_cluster_storage_capacity_bytes gauge\n",
            "# HELP hf3fs_cluster_storage_free_bytes Sum of free bytes reported by cached spaceInfo samples.\n",
            "# TYPE hf3fs_cluster_storage_free_bytes gauge\n",
            "# HELP hf3fs_cluster_storage_used_bytes Sum of target usedSize reported by mgmtd.\n",
            "# TYPE hf3fs_cluster_storage_used_bytes gauge\n",
            "# HELP hf3fs_cluster_storage_usage_percent Storage usage as a percentage of capacity (0 when capacity is 0).\n",
            "# TYPE hf3fs_cluster_storage_usage_percent gauge\n",
            "# HELP hf3fs_cluster_disk_errors_failed_disks Number of disks with I/O failures in cached chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_failed_disks gauge\n",
            "# HELP hf3fs_cluster_disk_errors_reported_disks Number of disks covered by cached chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_reported_disks gauge\n",
            "# HELP hf3fs_cluster_disk_errors_stale_nodes Number of storage nodes with stale chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_stale_nodes gauge\n",
            "# HELP hf3fs_cluster_disk_errors_unavailable_nodes Number of storage nodes with unavailable chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_unavailable_nodes gauge\n",
        );
        assert_eq!(text, expected);
        assert_eq!(text.matches("# HELP ").count(), METRIC_FAMILIES.len());
        assert_eq!(text.matches("# TYPE ").count(), METRIC_FAMILIES.len());
        assert!(text.ends_with('\n'));
    }

    #[test]
    fn missing_routing_snapshot_omits_version_and_marks_stale() {
        let from_cache = cluster_overview(&cluster_info("prod"), None);
        assert!(from_cache.routing.is_none());
        let rendered = overview_without_routing("prod");
        assert!(rendered.routing.is_none());

        let text = render_prometheus("0.3.5", 1, &[&from_cache]);
        assert!(
            !text
                .lines()
                .any(|line| line.starts_with("hf3fs_cluster_routing_version{")),
            "routing_version must be omitted when routing is None:\n{text}"
        );
        assert!(text.contains("hf3fs_cluster_routing_stale{cluster=\"prod\"} 1\n"));
        assert!(text.contains("hf3fs_webui_clusters_configured 1\n"));
        assert!(text.contains("hf3fs_cluster_nodes_total{cluster=\"prod\"} 0\n"));
        assert!(text.contains("hf3fs_cluster_storage_usage_percent{cluster=\"prod\"} 0\n"));
        assert!(!text.contains("hf3fs_cluster_nodes_by_status{"));
        assert!(!text.contains("hf3fs_cluster_chains_by_status{"));
        assert!(!text.contains("hf3fs_cluster_targets_by_state{"));
        assert!(!text.contains("is_test="));
    }

    #[test]
    fn populated_cluster_renders_exact_help_type_and_samples() {
        let overview = populated_overview("prod");
        let text = render_prometheus("0.3.5", 1, &[&overview]);
        let expected = concat!(
            "# HELP hf3fs_webui_info 3FS WebUI process information.\n",
            "# TYPE hf3fs_webui_info gauge\n",
            "hf3fs_webui_info{version=\"0.3.5\"} 1\n",
            "# HELP hf3fs_webui_clusters_configured Number of clusters configured in this WebUI deployment.\n",
            "# TYPE hf3fs_webui_clusters_configured gauge\n",
            "hf3fs_webui_clusters_configured 1\n",
            "# HELP hf3fs_cluster_routing_version Cached mgmtd routing-info version of the cluster.\n",
            "# TYPE hf3fs_cluster_routing_version gauge\n",
            "hf3fs_cluster_routing_version{cluster=\"prod\"} 42\n",
            "# HELP hf3fs_cluster_routing_stale 1 if the cached routing-info snapshot is stale or missing, 0 if fresh.\n",
            "# TYPE hf3fs_cluster_routing_stale gauge\n",
            "hf3fs_cluster_routing_stale{cluster=\"prod\"} 0\n",
            "# HELP hf3fs_cluster_nodes_total Number of nodes in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_nodes_total gauge\n",
            "hf3fs_cluster_nodes_total{cluster=\"prod\"} 3\n",
            "# HELP hf3fs_cluster_nodes_abnormal Number of nodes not in PRIMARY_MGMTD or HEARTBEAT_CONNECTED.\n",
            "# TYPE hf3fs_cluster_nodes_abnormal gauge\n",
            "hf3fs_cluster_nodes_abnormal{cluster=\"prod\"} 1\n",
            "# HELP hf3fs_cluster_nodes_critical Number of nodes in the derived CRITICAL resource state.\n",
            "# TYPE hf3fs_cluster_nodes_critical gauge\n",
            "hf3fs_cluster_nodes_critical{cluster=\"prod\"} 1\n",
            "# HELP hf3fs_cluster_nodes_syncing Number of nodes whose derived local status is SYNCING.\n",
            "# TYPE hf3fs_cluster_nodes_syncing gauge\n",
            "hf3fs_cluster_nodes_syncing{cluster=\"prod\"} 0\n",
            "# HELP hf3fs_cluster_nodes_by_status Number of nodes with the given mgmtd node status.\n",
            "# TYPE hf3fs_cluster_nodes_by_status gauge\n",
            "hf3fs_cluster_nodes_by_status{cluster=\"prod\",status=\"HEARTBEAT_CONNECTED\"} 2\n",
            "hf3fs_cluster_nodes_by_status{cluster=\"prod\",status=\"HEARTBEAT_FAILED\"} 1\n",
            "# HELP hf3fs_cluster_chains_total Number of chains in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_chains_total gauge\n",
            "hf3fs_cluster_chains_total{cluster=\"prod\"} 4\n",
            "# HELP hf3fs_cluster_chains_abnormal Number of chains not in SERVING status.\n",
            "# TYPE hf3fs_cluster_chains_abnormal gauge\n",
            "hf3fs_cluster_chains_abnormal{cluster=\"prod\"} 1\n",
            "# HELP hf3fs_cluster_chains_by_status Number of chains with the given derived chain status.\n",
            "# TYPE hf3fs_cluster_chains_by_status gauge\n",
            "hf3fs_cluster_chains_by_status{cluster=\"prod\",status=\"SERVING\"} 3\n",
            "hf3fs_cluster_chains_by_status{cluster=\"prod\",status=\"SYNCING\"} 1\n",
            "# HELP hf3fs_cluster_targets_total Number of targets in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_targets_total gauge\n",
            "hf3fs_cluster_targets_total{cluster=\"prod\"} 5\n",
            "# HELP hf3fs_cluster_targets_abnormal Number of targets not in SERVING public state.\n",
            "# TYPE hf3fs_cluster_targets_abnormal gauge\n",
            "hf3fs_cluster_targets_abnormal{cluster=\"prod\"} 1\n",
            "# HELP hf3fs_cluster_targets_by_state Number of targets with the given public state.\n",
            "# TYPE hf3fs_cluster_targets_by_state gauge\n",
            "hf3fs_cluster_targets_by_state{cluster=\"prod\",state=\"SERVING\"} 4\n",
            "hf3fs_cluster_targets_by_state{cluster=\"prod\",state=\"SYNCING\"} 1\n",
            "# HELP hf3fs_cluster_storage_nodes Number of storage nodes in the cached routing-info snapshot.\n",
            "# TYPE hf3fs_cluster_storage_nodes gauge\n",
            "hf3fs_cluster_storage_nodes{cluster=\"prod\"} 2\n",
            "# HELP hf3fs_cluster_storage_capacity_bytes Sum of storage capacity reported by cached spaceInfo samples.\n",
            "# TYPE hf3fs_cluster_storage_capacity_bytes gauge\n",
            "hf3fs_cluster_storage_capacity_bytes{cluster=\"prod\"} 1000\n",
            "# HELP hf3fs_cluster_storage_free_bytes Sum of free bytes reported by cached spaceInfo samples.\n",
            "# TYPE hf3fs_cluster_storage_free_bytes gauge\n",
            "hf3fs_cluster_storage_free_bytes{cluster=\"prod\"} 400\n",
            "# HELP hf3fs_cluster_storage_used_bytes Sum of target usedSize reported by mgmtd.\n",
            "# TYPE hf3fs_cluster_storage_used_bytes gauge\n",
            "hf3fs_cluster_storage_used_bytes{cluster=\"prod\"} 250\n",
            "# HELP hf3fs_cluster_storage_usage_percent Storage usage as a percentage of capacity (0 when capacity is 0).\n",
            "# TYPE hf3fs_cluster_storage_usage_percent gauge\n",
            "hf3fs_cluster_storage_usage_percent{cluster=\"prod\"} 25\n",
            "# HELP hf3fs_cluster_disk_errors_failed_disks Number of disks with I/O failures in cached chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_failed_disks gauge\n",
            "hf3fs_cluster_disk_errors_failed_disks{cluster=\"prod\"} 1\n",
            "# HELP hf3fs_cluster_disk_errors_reported_disks Number of disks covered by cached chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_reported_disks gauge\n",
            "hf3fs_cluster_disk_errors_reported_disks{cluster=\"prod\"} 8\n",
            "# HELP hf3fs_cluster_disk_errors_stale_nodes Number of storage nodes with stale chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_stale_nodes gauge\n",
            "hf3fs_cluster_disk_errors_stale_nodes{cluster=\"prod\"} 1\n",
            "# HELP hf3fs_cluster_disk_errors_unavailable_nodes Number of storage nodes with unavailable chunk-engine reports.\n",
            "# TYPE hf3fs_cluster_disk_errors_unavailable_nodes gauge\n",
            "hf3fs_cluster_disk_errors_unavailable_nodes{cluster=\"prod\"} 0\n",
        );
        assert_eq!(text, expected);

        let help_order: Vec<&str> = text
            .lines()
            .filter_map(|line| line.strip_prefix("# HELP "))
            .map(|line| line.split_whitespace().next().expect("metric name"))
            .collect();
        assert_eq!(help_order, family_names());
        for (name, _) in METRIC_FAMILIES {
            assert_eq!(
                text.matches(&format!("# TYPE {name} gauge\n")).count(),
                1,
                "TYPE header for {name}"
            );
        }
    }

    #[test]
    fn samples_are_sorted_by_cluster_name_independent_of_input_order() {
        let zeta = populated_overview("zeta");
        let alpha = populated_overview("alpha");
        let text = render_prometheus("1.0.0", 2, &[&zeta, &alpha]);
        let nodes: Vec<&str> = text
            .lines()
            .filter(|line| line.starts_with("hf3fs_cluster_nodes_total{"))
            .collect();
        assert_eq!(
            nodes,
            vec![
                "hf3fs_cluster_nodes_total{cluster=\"alpha\"} 3",
                "hf3fs_cluster_nodes_total{cluster=\"zeta\"} 3",
            ]
        );
        assert_eq!(text.matches("# HELP hf3fs_cluster_nodes_total ").count(), 1);
        assert!(!text.contains("is_test="));
    }

    #[test]
    fn stale_routing_emits_version_and_stale_one() {
        let mut overview = populated_overview("prod");
        if let Some(routing) = overview.routing.as_mut() {
            routing.stale = true;
            routing.version = 7;
        }
        let text = render_prometheus("1.0.0", 1, &[&overview]);
        assert!(text.contains("hf3fs_cluster_routing_version{cluster=\"prod\"} 7\n"));
        assert!(text.contains("hf3fs_cluster_routing_stale{cluster=\"prod\"} 1\n"));
    }

    #[test]
    fn cluster_query_filters_series_and_keeps_configured_count() {
        let prod = populated_overview("prod");
        let lab = populated_overview("lab");
        let overviews = [prod, lab];
        let selected = select_overviews(&overviews, Some("lab")).expect("lab is configured");
        let text = render_prometheus("1.0.0", overviews.len(), &selected);
        assert!(text.contains("cluster=\"lab\""));
        assert!(!text.contains("cluster=\"prod\""));
        assert!(text.contains("hf3fs_webui_clusters_configured 2\n"));

        let all = select_overviews(&overviews, None).expect("no filter");
        assert_eq!(all.len(), 2);
        let trimmed = select_overviews(&overviews, Some("  prod  ")).expect("trim");
        assert_eq!(trimmed.len(), 1);
        assert_eq!(trimmed[0].cluster, "prod");
        let empty_param = select_overviews(&overviews, Some("")).expect("empty is no filter");
        assert_eq!(empty_param.len(), 2);
    }

    #[test]
    fn unknown_cluster_query_is_not_found() {
        let prod = populated_overview("prod");
        let err = select_overviews(&[prod], Some("missing")).expect_err("unknown cluster");
        assert_eq!(err.status, StatusCode::NOT_FOUND);
        assert_eq!(err.code, "not_found");
        assert_eq!(err.message, "cluster 'missing' not found");

        let err = select_overviews(&[], Some("prod")).expect_err("empty list");
        assert_eq!(err.status, StatusCode::NOT_FOUND);
        assert_eq!(err.message, "cluster 'prod' not found");
    }

    #[test]
    fn openapi_document_registers_metrics_path() {
        let (_, document) = routes().split_for_parts();
        let json = serde_json::to_value(&document).expect("document serializes");
        let get = &json["paths"]["/api/v1/metrics"]["get"];
        assert!(get.is_object(), "missing GET /api/v1/metrics");
        assert_eq!(get["tags"][0], "Global");
        let params: Vec<&str> = get["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert_eq!(params, vec!["cluster"]);
        assert!(get["responses"]["200"].is_object());
        assert!(get["responses"]["401"].is_object());
        assert!(get["responses"]["404"].is_object());
        let content = get["responses"]["200"]["content"]
            .as_object()
            .expect("200 content");
        assert!(
            content.keys().any(|key| key.starts_with("text/plain")),
            "200 content types: {:?}",
            content.keys().collect::<Vec<_>>()
        );
        assert_eq!(
            get["responses"]["404"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/ErrorBody"
        );
    }

    #[test]
    fn prometheus_response_sets_exposition_headers() {
        let response = prometheus_response("hf3fs_webui_info 1\n".to_string());
        assert_eq!(response.status(), StatusCode::OK);
        assert_eq!(
            response
                .headers()
                .get(header::CONTENT_TYPE)
                .expect("content-type")
                .to_str()
                .expect("utf-8"),
            PROMETHEUS_CONTENT_TYPE
        );
        assert_eq!(
            response
                .headers()
                .get(header::CACHE_CONTROL)
                .expect("cache-control")
                .to_str()
                .expect("utf-8"),
            "no-store"
        );
    }

    #[test]
    fn format_float_is_compact_and_handles_non_finite() {
        assert_eq!(format_float(0.0), "0");
        assert_eq!(format_float(25.0), "25");
        assert_eq!(format_float(12.5), "12.5");
        assert_eq!(format_float(f64::NAN), "NaN");
        assert_eq!(format_float(f64::INFINITY), "+Inf");
        assert_eq!(format_float(f64::NEG_INFINITY), "-Inf");
    }
}
