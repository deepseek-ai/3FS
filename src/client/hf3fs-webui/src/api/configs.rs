//! Configs API: per-node-type config version/status summary and config content
//! with an optional diff.
//!
//! This is the only `/api/v1` resource next to chunks that issues live mgmtd
//! RPCs per request, mirroring the Configs pages:
//!
//! * list: one `getConfigVersions` call;
//! * detail: `getConfig` for the requested version, an optional `getConfig` for
//!   the diff version, then `getConfigVersions` for the latest version — up to
//!   three sequential calls, exactly like `handle_config_detail`.
//!
//! RPC failures never become `5xx`: they degrade to `warnings` (list) or
//! `config: null` plus a warning (detail), matching how the pages render a
//! degraded view instead of an error page.

use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{ConfigInfo, ConfigStatus, ListClientSessionsRsp, MgmtdClient, RoutingInfo};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::state::ClusterInfo;
use crate::views::diff::{self, DiffTag};

use super::nodes::{parse_node_type_arg, NODE_TYPE_ORDER};
use super::schemas::{ErrorBody, Meta};
use super::{json_ok, load_cluster, meta as meta_of, ApiError, ApiResult};

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// Config-status histogram of one node type, over routing-info nodes only.
///
/// Every key is always present so consumers get a fixed shape.
#[derive(Debug, Clone, Copy, Serialize, ToSchema)]
pub struct ConfigStatusCounts {
    #[serde(rename = "NORMAL")]
    pub normal: usize,
    #[serde(rename = "DIRTY")]
    pub dirty: usize,
    #[serde(rename = "FAILED")]
    pub failed: usize,
    #[serde(rename = "STALE")]
    pub stale: usize,
    #[serde(rename = "UNKNOWN")]
    pub unknown: usize,
}

/// One Configs page row: per-node-type config version/status summary.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ConfigTypeRow {
    #[schema(value_type = String)]
    pub node_type: &'static str,
    /// Routing-info nodes plus client sessions of the type (the "Nodes"
    /// column).
    pub node_count: usize,
    /// Whether routing info or client sessions reported this type (mgmtd-only
    /// types have no data).
    pub has_data: bool,
    /// Observed config versions, descending and deduplicated.
    pub config_versions: Vec<u64>,
    /// Latest config version reported by mgmtd; 0 when unknown.
    pub latest_version: u64,
    /// Config-status counts over routing-info nodes only.
    pub status_counts: ConfigStatusCounts,
}

/// `GET /api/v1/clusters/{cluster}/configs` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ConfigsListResponse {
    pub meta: Meta,
    /// Live mgmtd `getConfigVersions` map: node type -> latest config version.
    /// Empty when that RPC failed (see `warnings`).
    pub latest_versions: BTreeMap<String, u64>,
    /// Per-node-type rows in the page's fixed order (MGMTD … META_CACHE_DIRECTORY);
    /// only types with live nodes/sessions or mgmtd config data are listed.
    pub types: Vec<ConfigTypeRow>,
    /// Non-fatal RPC errors; the response is degraded instead of an error.
    pub warnings: Vec<String>,
}

/// Config content of one version.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ConfigContent {
    pub version: u64,
    /// Free-form config description recorded by mgmtd.
    pub desc: String,
    /// Raw config text.
    pub content: String,
}

/// One line of a config diff.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ConfigDiffLine {
    /// `equal`, `delete` (only in the base version) or `insert` (only in the
    /// requested version).
    #[schema(value_type = String)]
    pub tag: &'static str,
    /// 1-based line number in the base (diff) version; `null` for inserts.
    pub base_line: Option<usize>,
    /// 1-based line number in the requested version; `null` for deletes.
    pub head_line: Option<usize>,
    pub text: String,
}

/// Line-level diff between the base (compare-against) and head (requested)
/// config. Unchanged lines are not folded: the complete line list is returned.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ConfigDiff {
    /// Version the diff is computed against (the `?diff=` selector).
    pub base_version: u64,
    /// Version of the displayed config.
    pub head_version: u64,
    pub lines: Vec<ConfigDiffLine>,
}

/// `GET /api/v1/clusters/{cluster}/configs/{node_type}/{version}` response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ConfigDetailResponse {
    pub meta: Meta,
    #[schema(value_type = String)]
    pub node_type: &'static str,
    /// Version selector exactly as requested: `latest` or a version number.
    pub requested_version: String,
    /// Version of the returned config (mgmtd's resolved version for `latest`;
    /// the requested version itself when the config is unavailable).
    pub resolved_version: u64,
    /// Latest config version reported by mgmtd for the node type; falls back
    /// to `resolved_version` when that RPC fails.
    pub latest_version: u64,
    /// Config content; `null` when the RPC failed or mgmtd has no such config
    /// (see `warnings`).
    pub config: Option<ConfigContent>,
    /// Requested diff; `null` when not requested or either side is unavailable.
    pub diff: Option<ConfigDiff>,
    /// Non-fatal RPC errors; the response is degraded instead of an error.
    pub warnings: Vec<String>,
}

// ---------------------------------------------------------------------------
// List: per-node-type summary
// ---------------------------------------------------------------------------

/// Per-node-type config summary (one Configs page row).
#[derive(Debug, Default)]
struct TypeSummary {
    /// Routing-info nodes plus client sessions of the type (the page's "Nodes"
    /// column).
    node_count: usize,
    /// Observed config versions: every routing-info node's `configVersion`
    /// (including 0, like the page) plus client-session versions > 0.
    versions: BTreeSet<u64>,
    /// Config-status counts over routing-info nodes only.
    status_counts: StatusCounts,
}

/// `ConfigStatus` histogram.
#[derive(Debug, Default, Clone, Copy)]
struct StatusCounts {
    normal: usize,
    dirty: usize,
    failed: usize,
    stale: usize,
    unknown: usize,
}

impl StatusCounts {
    fn add(&mut self, status: ConfigStatus) {
        match status {
            ConfigStatus::Normal => self.normal += 1,
            ConfigStatus::Dirty => self.dirty += 1,
            ConfigStatus::Failed => self.failed += 1,
            ConfigStatus::Stale => self.stale += 1,
            ConfigStatus::Unknown => self.unknown += 1,
        }
    }

    /// Always emit every key, so consumers get a fixed shape.
    fn to_model(self) -> ConfigStatusCounts {
        ConfigStatusCounts {
            normal: self.normal,
            dirty: self.dirty,
            failed: self.failed,
            stale: self.stale,
            unknown: self.unknown,
        }
    }
}

/// Group routing-info nodes and cached client sessions by node type, exactly
/// like the Configs page's first two passes.
///
/// Node counts and versions include client sessions (FUSE clients register as
/// sessions, not as routing-info nodes); status counts are over routing-info
/// nodes only, per the API contract.
fn summarize_config_types(
    info: &RoutingInfo,
    sessions: Option<&ListClientSessionsRsp>,
) -> HashMap<&'static str, TypeSummary> {
    let mut summaries: HashMap<&'static str, TypeSummary> = HashMap::new();
    for node in info.nodes.values() {
        let entry = summaries
            .entry(components::node_type_str(&node.node_type))
            .or_default();
        entry.node_count += 1;
        entry.versions.insert(node.config_version);
        entry.status_counts.add(node.config_status);
    }
    if let Some(rsp) = sessions {
        for session in &rsp.sessions {
            let entry = summaries
                .entry(components::node_type_str(&session.node_type))
                .or_default();
            entry.node_count += 1;
            if session.config_version > 0 {
                entry.versions.insert(session.config_version);
            }
        }
    }
    summaries
}

/// `GET /api/v1/clusters/{cluster}/configs`
///
/// Response: `{meta, latest_versions, types, warnings}`.
/// - `latest_versions` is the live mgmtd `getConfigVersions` map (empty plus a
///   warning when that RPC fails);
/// - `types` is in the page's fixed order (MGMTD … META_CACHE_DIRECTORY) and
///   only contains types with routing-info nodes, client sessions or mgmtd
///   config data;
/// - per type: `node_count`, `has_data`, `config_versions` (descending, deduped),
///   `latest_version` (0 when unknown) and `status_counts`.
///
/// `503` when routing info has never been fetched; the live RPC failure is not
/// an error (see `warnings`).
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/configs",
    tag = "Configs",
    summary = "Per-node-type config versions and status",
    description = "One row per node type: node/session count, observed config versions (descending), the mgmtd latest version and a config-status histogram. Node/session data comes from the cached routing info and cached client sessions; latest_versions comes from a live mgmtd getConfigVersions RPC issued on every request. An RPC failure does not become a 5xx: it degrades to an entry in warnings with an empty latest_versions map, matching how the Configs page renders a degraded view.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
    ),
    responses(
        (status = 200, description = "Config version/status summary document.", body = ConfigsListResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn list(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let cluster = load_cluster(&state, &cluster_name).await?;

    // Short cache read: build the summary, then issue the live RPC unlocked.
    let (meta, summaries) = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        let info = super::routing_info(entry)?;
        let meta = meta_of(&cluster, entry);
        let sessions = entry.and_then(|e| e.client_sessions.as_ref());
        (meta, summarize_config_types(info, sessions))
    };

    let client = mgmtd_client(&cluster);
    let mut warnings: Vec<String> = Vec::new();
    let latest_versions: BTreeMap<String, u64> = match client.get_config_versions().await {
        Ok(rsp) => rsp.versions.into_iter().collect(),
        Err(err) => {
            warnings.push(format!("getConfigVersions failed: {err}"));
            BTreeMap::new()
        }
    };

    let mut types: Vec<ConfigTypeRow> = Vec::new();
    for node_type in NODE_TYPE_ORDER {
        let type_name = components::node_type_str(&node_type);
        let summary = summaries.get(type_name);
        let latest_version = latest_versions.get(type_name).copied().unwrap_or(0);
        // Page rule: skip types with no live nodes/sessions and no mgmtd data.
        if summary.is_none() && latest_version == 0 {
            continue;
        }
        let node_count = summary.map(|s| s.node_count).unwrap_or(0);
        let config_versions: Vec<u64> = summary
            .map(|s| s.versions.iter().rev().copied().collect())
            .unwrap_or_default();
        let status_counts = summary
            .map(|s| s.status_counts)
            .unwrap_or_default()
            .to_model();
        types.push(ConfigTypeRow {
            node_type: type_name,
            node_count,
            has_data: summary.is_some(),
            config_versions,
            latest_version,
            status_counts,
        });
    }

    Ok(json_ok(ConfigsListResponse {
        meta,
        latest_versions,
        types,
        warnings,
    }))
}

// ---------------------------------------------------------------------------
// Detail: one config, optionally diffed against another version
// ---------------------------------------------------------------------------

/// Config version selector: `latest` (mgmtd resolves the newest) or an exact
/// version number.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum VersionSpec {
    Latest,
    Exact(u64),
}

impl VersionSpec {
    /// Version number passed to `getConfig`; `0` means `exactVersion=false`
    /// ("latest") in the mgmtd request, so `latest` and `0` are equivalent.
    fn wire_version(self) -> u64 {
        match self {
            VersionSpec::Latest => 0,
            VersionSpec::Exact(version) => version,
        }
    }

    /// Canonical request form echoed back as `requested_version`.
    fn requested(self) -> String {
        match self {
            VersionSpec::Latest => "latest".to_string(),
            VersionSpec::Exact(version) => version.to_string(),
        }
    }
}

/// Parse the `{version}` path segment: the literal `latest` or a `u64`.
fn parse_config_version(raw: &str) -> Result<VersionSpec, ApiError> {
    if raw == "latest" {
        return Ok(VersionSpec::Latest);
    }
    raw.parse::<u64>().map(VersionSpec::Exact).map_err(|_| {
        ApiError::bad_request(format!(
            "invalid version '{raw}'; expected 'latest' or a non-negative integer"
        ))
    })
}

/// Parse the optional `?diff=` query parameter: absent/`none` disables the
/// diff, `latest` compares against the newest config, a `u64` against that
/// exact version. Anything else is `400`.
fn parse_diff(raw: Option<&str>) -> Result<Option<VersionSpec>, ApiError> {
    match raw.map(str::trim) {
        None | Some("") | Some("none") => Ok(None),
        Some("latest") => Ok(Some(VersionSpec::Latest)),
        Some(value) => value
            .parse::<u64>()
            .map(|v| Some(VersionSpec::Exact(v)))
            .map_err(|_| {
                ApiError::bad_request(format!(
                    "invalid diff '{value}'; expected 'none', 'latest' or a non-negative integer"
                ))
            }),
    }
}

/// Build the line-level diff between the base (compare-against) config and the
/// head (currently requested) config.
///
/// Directions match the Config detail page: `base_line` numbers come from the
/// diff version and `head_line` numbers from the requested version, so a line
/// only present in the base is a `delete` and one only present in the head is
/// an `insert`. Unlike the page, unchanged lines are not folded — the API
/// returns the complete list.
fn build_diff(
    base_version: u64,
    head_version: u64,
    base_content: &str,
    head_content: &str,
) -> ConfigDiff {
    let lines: Vec<ConfigDiffLine> = diff::diff_lines(base_content, head_content)
        .into_iter()
        .map(|line| {
            let tag = match line.tag {
                DiffTag::Equal => "equal",
                DiffTag::Delete => "delete",
                DiffTag::Insert => "insert",
            };
            ConfigDiffLine {
                tag,
                base_line: line.left_num,
                head_line: line.right_num,
                text: line.text,
            }
        })
        .collect();
    ConfigDiff {
        base_version,
        head_version,
        lines,
    }
}

/// `GET /api/v1/clusters/{cluster}/configs/{node_type}/{version}`
///
/// `node_type` is a node-type wire string (`400` with the allowed values when
/// unknown); `version` is `latest` or a `u64` (`400` otherwise). Query `diff` is
/// `none` (default), `latest` or a `u64`; anything else is `400`.
///
/// Response: `{meta, node_type, requested_version, resolved_version,
/// latest_version, config, diff, warnings}`. `config` is `null` plus a warning
/// when the RPC fails or mgmtd has no such config; `diff` is `null` when not
/// requested or when either side is unavailable. Live RPC failures never become
/// `5xx`.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/configs/{node_type}/{version}",
    tag = "Configs",
    summary = "Config content, optionally diffed",
    description = "Content of one config version, optionally with a line-level diff against another version. This operation issues live mgmtd RPCs on every request, up to three sequential calls: getConfig for the requested version, getConfig for the diff base (only when ?diff= is set and the requested config is available), then getConfigVersions for the latest version. RPC failures never become a 5xx: a missing config yields config null plus a warning, and a missing diff side yields diff null plus a warning, instead of an error. The diff's base_line numbers come from the diff version and head_line numbers from the requested version, so a line only in the base is a \"delete\" and one only in the request is an \"insert\"; unchanged lines are not folded.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("node_type" = String, Path, description = "Node-type wire string (e.g. STORAGE, META); an unknown value is 400 and the error lists the accepted values."),
        ("version" = String, Path, description = "`latest` (mgmtd resolves the newest version) or an exact non-negative config version number."),
        ("diff" = Option<String>, Query, description = "Version to diff against: `none` (default), `latest` or an exact non-negative version number. Any other value is 400."),
    ),
    responses(
        (status = 200, description = "Config content and optional diff document.", body = ConfigDetailResponse),
        (status = 400, description = "Invalid node type, version or diff selector.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
    )
)]
pub async fn detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster_name, node_type_raw, version_raw)): Path<(String, String, String)>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let cluster = load_cluster(&state, &cluster_name).await?;
    let node_type = parse_node_type_arg(&node_type_raw)?;
    let version = parse_config_version(&version_raw)?;
    let diff = parse_diff(query.get("diff").map(String::as_str))?;
    let type_name = components::node_type_str(&node_type);

    // Short cache read for the response metadata.
    let meta = {
        let cache = state.app.caches.read().await;
        meta_of(&cluster, cache.get(&cluster.name))
    };

    let client = mgmtd_client(&cluster);
    let mut warnings: Vec<String> = Vec::new();

    // 1. Primary getConfig (exact version, or newest when `latest`).
    let config_info: Option<ConfigInfo> =
        match client.get_config(node_type, version.wire_version()).await {
            Ok(rsp) => match rsp.info {
                Some(info) => Some(info),
                None => {
                    warnings.push(format!(
                        "no config found for {type_name} version {}",
                        version.requested()
                    ));
                    None
                }
            },
            Err(err) => {
                warnings.push(format!("getConfig failed: {err}"));
                None
            }
        };
    let resolved_version = config_info
        .as_ref()
        .map(|info| info.config_version)
        .unwrap_or_else(|| version.wire_version());

    // 2. Optional diff getConfig. The page only renders a diff when the primary
    //    config is available, so a missing head config silently yields no diff.
    let diff_value = match (diff, config_info.as_ref()) {
        (Some(spec), Some(head)) => match client.get_config(node_type, spec.wire_version()).await {
            Ok(rsp) => match rsp.info {
                Some(base) => Some(build_diff(
                    base.config_version,
                    resolved_version,
                    &base.content,
                    &head.content,
                )),
                None => {
                    warnings.push(format!(
                        "no config found for diff version {}",
                        spec.requested()
                    ));
                    None
                }
            },
            Err(err) => {
                warnings.push(format!("diff getConfig failed: {err}"));
                None
            }
        },
        _ => None,
    };

    // 3. getConfigVersions for the latest version (page order and fallback:
    //    the resolved version when the RPC fails).
    let latest_version = match client.get_config_versions().await {
        Ok(rsp) => rsp.versions.get(type_name).copied().unwrap_or(0),
        Err(err) => {
            warnings.push(format!("getConfigVersions failed: {err}"));
            resolved_version
        }
    };

    let config = config_info.map(|info| ConfigContent {
        version: info.config_version,
        desc: info.desc,
        content: info.content,
    });

    Ok(json_ok(ConfigDetailResponse {
        meta,
        node_type: type_name,
        requested_version: version.requested(),
        resolved_version,
        latest_version,
        config,
        diff: diff_value,
        warnings,
    }))
}

/// Mgmtd client for a cluster, authenticated with the cluster's mgmtd token
/// (`auth_token` from `config.toml`), exactly like the page handlers.
fn mgmtd_client(cluster: &ClusterInfo) -> MgmtdClient {
    MgmtdClient::new(cluster.endpoints.clone(), cluster.name.clone())
        .with_auth(cluster.auth_token.clone())
}

#[cfg(test)]
mod tests {
    use serde_json::{json, to_value, Value};

    use super::*;
    use hf3fs_client::{ClientSession, NodeInfo, NodeType, ReleaseVersion};

    /// Assert the schema property names of a response model (order-insensitive).
    fn assert_props(schemas: &Value, name: &str, expected: &[&str]) {
        let properties = schemas[name]["properties"]
            .as_object()
            .unwrap_or_else(|| panic!("missing schema {name}"));
        let mut names: Vec<&str> = properties.keys().map(String::as_str).collect();
        names.sort_unstable();
        let mut expected = expected.to_vec();
        expected.sort_unstable();
        assert_eq!(names, expected, "unexpected property set for {name}");
    }

    fn node(node_type: NodeType, config_version: u64, config_status: ConfigStatus) -> NodeInfo {
        NodeInfo {
            node_type,
            config_version,
            config_status,
            ..Default::default()
        }
    }

    fn routing(nodes: &[NodeInfo]) -> RoutingInfo {
        let mut info = RoutingInfo::default();
        for (index, node) in nodes.iter().enumerate() {
            info.nodes.insert((index + 1).to_string(), node.clone());
        }
        info
    }

    fn session(node_type: NodeType, config_version: u64) -> ClientSession {
        ClientSession {
            node_type,
            config_version,
            release_version: ReleaseVersion::default(),
            ..Default::default()
        }
    }

    #[test]
    fn version_and_diff_parsing() {
        assert_eq!(parse_config_version("latest").unwrap(), VersionSpec::Latest);
        assert_eq!(parse_config_version("42").unwrap(), VersionSpec::Exact(42));
        assert!(parse_config_version("newest").is_err());
        assert!(parse_config_version("-1").is_err());

        assert_eq!(parse_diff(None).unwrap(), None);
        assert_eq!(parse_diff(Some("")).unwrap(), None);
        assert_eq!(parse_diff(Some("none")).unwrap(), None);
        assert_eq!(
            parse_diff(Some("latest")).unwrap(),
            Some(VersionSpec::Latest)
        );
        assert_eq!(parse_diff(Some("7")).unwrap(), Some(VersionSpec::Exact(7)));
        assert!(parse_diff(Some("prev")).is_err());

        // `latest` and the literal version 0 are the same mgmtd request.
        assert_eq!(VersionSpec::Latest.wire_version(), 0);
        assert_eq!(VersionSpec::Exact(0).wire_version(), 0);
        assert_eq!(VersionSpec::Exact(3).wire_version(), 3);
        assert_eq!(VersionSpec::Latest.requested(), "latest");
        assert_eq!(VersionSpec::Exact(3).requested(), "3");
    }

    #[test]
    fn summaries_group_nodes_and_sessions_like_the_page() {
        let info = routing(&[
            node(NodeType::Storage, 42, ConfigStatus::Dirty),
            node(NodeType::Storage, 40, ConfigStatus::Normal),
        ]);
        let sessions = ListClientSessionsRsp {
            sessions: vec![
                session(NodeType::Fuse, 7),
                // Version 0 sessions are not listed (page rule).
                session(NodeType::Fuse, 0),
                session(NodeType::Storage, 43),
            ],
            bootstrapping: false,
        };
        let summaries = summarize_config_types(&info, Some(&sessions));

        let storage = &summaries["STORAGE"];
        // 2 routing nodes + 1 storage client session.
        assert_eq!(storage.node_count, 3);
        // Node version 0 is kept (page rule); session versions > 0 are added.
        assert_eq!(
            storage.versions.iter().rev().copied().collect::<Vec<_>>(),
            vec![43, 42, 40]
        );
        // Status counts are over routing-info nodes only.
        assert_eq!(storage.status_counts.dirty, 1);
        assert_eq!(storage.status_counts.normal, 1);
        assert_eq!(storage.status_counts.failed, 0);

        let fuse = &summaries["FUSE"];
        assert_eq!(fuse.node_count, 2);
        assert_eq!(fuse.versions.iter().copied().collect::<Vec<_>>(), vec![7]);
        assert_eq!(fuse.status_counts.normal, 0);

        assert!(!summaries.contains_key("META"));
    }

    #[test]
    fn diff_lines_use_base_and_head_line_numbers() {
        let value = to_value(build_diff(3, 4, "a\nb\nc", "a\nc\nd")).unwrap();
        assert_eq!(value["base_version"], 3);
        assert_eq!(value["head_version"], 4);
        let lines = value["lines"].as_array().unwrap();
        let summary: Vec<(&str, Value, Value)> = lines
            .iter()
            .map(|line| {
                (
                    line["tag"].as_str().unwrap(),
                    line["base_line"].clone(),
                    line["head_line"].clone(),
                )
            })
            .collect();
        assert_eq!(
            summary,
            vec![
                ("equal", json!(1), json!(1)),
                ("delete", json!(2), Value::Null),
                ("equal", json!(3), json!(2)),
                ("insert", Value::Null, json!(3)),
            ]
        );
    }

    #[test]
    fn status_counts_always_emit_all_keys() {
        let mut counts = StatusCounts::default();
        counts.add(ConfigStatus::Dirty);
        counts.add(ConfigStatus::Unknown);
        let value = to_value(counts.to_model()).unwrap();
        assert_eq!(value["NORMAL"], 0);
        assert_eq!(value["DIRTY"], 1);
        assert_eq!(value["FAILED"], 0);
        assert_eq!(value["STALE"], 0);
        assert_eq!(value["UNKNOWN"], 1);
    }

    #[test]
    fn openapi_document_registers_both_paths_and_typed_bodies() {
        let (_, document) = routes().split_for_parts();
        let json = to_value(&document).expect("document serializes");
        let schemas = &json["components"]["schemas"];
        for name in [
            "ConfigsListResponse",
            "ConfigTypeRow",
            "ConfigStatusCounts",
            "ConfigDetailResponse",
            "ConfigContent",
            "ConfigDiff",
            "ConfigDiffLine",
        ] {
            assert!(schemas[name].is_object(), "missing schema {name}");
        }
        // The status histogram keys keep their uppercase wire names.
        let status_props = &schemas["ConfigStatusCounts"]["properties"];
        for key in ["NORMAL", "DIRTY", "FAILED", "STALE", "UNKNOWN"] {
            assert!(status_props[key].is_object(), "missing status key {key}");
        }

        let list_path = "/api/v1/clusters/{cluster}/configs";
        let detail_path = "/api/v1/clusters/{cluster}/configs/{node_type}/{version}";
        assert_eq!(json["paths"][list_path]["get"]["tags"][0], "Configs");
        assert_eq!(json["paths"][detail_path]["get"]["tags"][0], "Configs");
        assert_eq!(
            json["paths"][list_path]["get"]["responses"]["200"]["content"]["application/json"]
                ["schema"]["$ref"],
            "#/components/schemas/ConfigsListResponse"
        );
        assert_eq!(
            json["paths"][detail_path]["get"]["responses"]["200"]["content"]["application/json"]
                ["schema"]["$ref"],
            "#/components/schemas/ConfigDetailResponse"
        );
        let params: Vec<&str> = json["paths"][detail_path]["get"]["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert_eq!(params, vec!["cluster", "node_type", "version", "diff"]);

        // JSON property names are snake_case and complete.
        assert_props(
            schemas,
            "ConfigsListResponse",
            &["meta", "latest_versions", "types", "warnings"],
        );
        assert_props(
            schemas,
            "ConfigTypeRow",
            &[
                "node_type",
                "node_count",
                "has_data",
                "config_versions",
                "latest_version",
                "status_counts",
            ],
        );
        assert_props(
            schemas,
            "ConfigDetailResponse",
            &[
                "meta",
                "node_type",
                "requested_version",
                "resolved_version",
                "latest_version",
                "config",
                "diff",
                "warnings",
            ],
        );
        assert_props(
            schemas,
            "ConfigDiff",
            &["base_version", "head_version", "lines"],
        );
        assert_props(
            schemas,
            "ConfigDiffLine",
            &["tag", "base_line", "head_line", "text"],
        );
    }
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

/// `/api/v1` routes of this module, collected into the OpenAPI document by
/// `utoipa-axum`.
pub fn routes() -> utoipa_axum::router::OpenApiRouter<std::sync::Arc<crate::context::WrappedState>>
{
    use utoipa_axum::routes;
    utoipa_axum::router::OpenApiRouter::new()
        .routes(routes!(list))
        .routes(routes!(detail))
}
