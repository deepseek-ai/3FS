use std::collections::BTreeMap;
use std::collections::HashMap;
use std::collections::HashSet;
use std::path::PathBuf;

use crate::disk_alerts::{DiskAlertJournal, DiskAlertsResponse};

#[cfg(test)]
mod auth_tests;
#[cfg(test)]
mod chain_history_tests;
#[cfg(test)]
mod refresh_tests;

const CHAIN_HISTORY_RETENTION_DAYS: i64 = 14;
const CHAIN_HISTORY_CLEANUP_BATCH_SIZE: usize = 1_000;
const CHAIN_HISTORY_CLEANUP_INTERVAL: std::time::Duration = std::time::Duration::from_secs(3600);

/// Normalize an endpoint URL obtained from routing info.
///
/// All endpoints in the routing info use the `rdma://` scheme, which must be
/// replaced with `http://` before being passed to the RPC clients.
pub fn normalize_endpoint_pub(ep: &str) -> String {
    let lower = ep.to_ascii_lowercase();
    if let Some(rest) = lower.strip_prefix("rdma://") {
        format!("http://{rest}")
    } else {
        ep.to_string()
    }
}

fn normalize_endpoint(ep: &str) -> String {
    normalize_endpoint_pub(ep)
}

fn public_state_str(s: &hf3fs_client::PublicTargetState) -> &'static str {
    match s {
        hf3fs_client::PublicTargetState::Invalid => "INVALID",
        hf3fs_client::PublicTargetState::Serving => "SERVING",
        hf3fs_client::PublicTargetState::Lastsrv => "LASTSRV",
        hf3fs_client::PublicTargetState::Syncing => "SYNCING",
        hf3fs_client::PublicTargetState::Waiting => "WAITING",
        hf3fs_client::PublicTargetState::Offline => "OFFLINE",
    }
}

/// Filter a `RoutingInfo` in place, dropping entries that should be hidden.
///
/// - Nodes are filtered when BOTH their id and hostname match an entry in
///   `filter_nodes` (node id -> hostname).
/// - Targets are filtered when they live on a filtered node, or their id
///   (as a decimal string) starts with `target_prefix`.
/// - Chains are filtered when every one of their targets is filtered, or their
///   id (as a decimal string) starts with `chain_prefix`.
///
/// Filtering once here means the rest of the app can operate on the
/// already-filtered routing info.
fn filter_routing_info(
    info: &mut hf3fs_client::RoutingInfo,
    filter: &BTreeMap<String, String>,
    chain_prefix: &str,
    target_prefix: &str,
) {
    if filter.is_empty() && chain_prefix.is_empty() && target_prefix.is_empty() {
        return;
    }

    // Determine which node ids are filtered (id + hostname both match).
    let mut filtered_node_ids: HashSet<u32> = HashSet::new();
    if !filter.is_empty() {
        for (node_id_str, node) in &info.nodes {
            let node_id: u32 = node_id_str.parse().unwrap_or(0);
            if filter
                .get(&node_id.to_string())
                .map(|h| h == &node.app.hostname)
                .unwrap_or(false)
            {
                filtered_node_ids.insert(node_id);
            }
        }
    }

    // Determine which target ids are filtered: either they live on a filtered
    // node, or their id prefix matches the target prefix filter.
    let mut filtered_target_ids: HashSet<u64> = HashSet::new();
    for (target_id_str, target) in &info.targets {
        let on_filtered_node = target
            .node_id
            .map(|nid| filtered_node_ids.contains(&nid))
            .unwrap_or(false);
        let prefix_matches = !target_prefix.is_empty() && target_id_str.starts_with(target_prefix);
        if on_filtered_node || prefix_matches {
            if let Ok(target_id) = target_id_str.parse::<u64>() {
                filtered_target_ids.insert(target_id);
            }
        }
    }

    // Filter chains: drop chains whose id prefix matches, drop filtered targets
    // (and preferred-order entries), then drop chains left with no targets.
    info.chains.retain(|chain_id_str, chain| {
        if !chain_prefix.is_empty() && chain_id_str.starts_with(chain_prefix) {
            return false;
        }
        if chain.targets.is_empty() {
            return true;
        }
        chain
            .targets
            .retain(|ct| !filtered_target_ids.contains(&ct.target_id));
        chain
            .preferred_target_order
            .retain(|tid| !filtered_target_ids.contains(tid));
        !chain.targets.is_empty()
    });

    // Remove filtered targets.
    info.targets.retain(|target_id_str, _| {
        target_id_str
            .parse::<u64>()
            .map(|tid| !filtered_target_ids.contains(&tid))
            .unwrap_or(true)
    });

    // Remove the filtered nodes themselves.
    info.nodes.retain(|node_id_str, _| {
        node_id_str
            .parse::<u32>()
            .map(|nid| !filtered_node_ids.contains(&nid))
            .unwrap_or(true)
    });
}

// ---------------------------------------------------------------------------
// ChainHistoryEntry — one recorded version-change snapshot for a chain
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
pub struct ChainHistoryEntry {
    pub chain_version: u32,
    /// JSON-encoded Vec<ChainTargetSnapshot>
    pub targets_json: String,
    pub recorded_at: String,
}

/// A lightweight, serialisable snapshot of a single chain target.
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
pub struct ChainTargetSnapshot {
    pub target_id: u64,
    pub public_state: String,
}

// ---------------------------------------------------------------------------
// StorageSpaceCache — per-node cached SpaceInfo results
// ---------------------------------------------------------------------------

/// Cached space-info data for a single storage node.
#[derive(Debug, Clone)]
pub struct StorageNodeSpaceInfo {
    /// Per-disk space info returned by the node.
    pub disks: Vec<hf3fs_client::SpaceInfo>,
    /// When this data was last successfully fetched.
    pub fetched_at: String,
    /// Error from the last fetch attempt, if any.
    pub last_error: Option<String>,
}

/// Cached chunk engine usage for a single storage node.
#[derive(Debug, Clone, Default)]
pub struct StorageNodeChunkEngineUsage {
    pub disks: Vec<hf3fs_client::ChunkEngineUsagePerDisk>,
    /// Time of the last successful poll; empty until a response is received.
    pub fetched_at: String,
    pub last_error: Option<String>,
}

impl StorageNodeChunkEngineUsage {
    pub fn polling_status(&self) -> &'static str {
        if self.fetched_at.is_empty() {
            "UNAVAILABLE"
        } else if self.last_error.is_some() {
            "STALE"
        } else {
            "CURRENT"
        }
    }

    fn record_result(
        &mut self,
        result: Result<hf3fs_client::ChunkEngineUsageRsp, hf3fs_client::ClientError>,
        fetched_at: &str,
    ) {
        match result {
            Ok(rsp) => {
                self.disks = rsp.disks;
                self.fetched_at = fetched_at.to_string();
                self.last_error = None;
            }
            Err(err) => self.last_error = Some(err.to_string()),
        }
    }
}

/// Counts disks with an I/O error flag, including explicitly marked stale data.
#[derive(Debug, Default, PartialEq, Eq)]
pub struct DiskErrorSummary {
    pub failed_disks: usize,
    pub reported_disks: usize,
    pub current_nodes: usize,
    pub stale_nodes: usize,
    pub unavailable_nodes: usize,
}

pub fn summarize_disk_errors(
    info: &hf3fs_client::RoutingInfo,
    usage: &HashMap<u32, StorageNodeChunkEngineUsage>,
) -> DiskErrorSummary {
    let mut summary = DiskErrorSummary::default();
    for (node_id, node) in &info.nodes {
        if node.node_type != hf3fs_client::NodeType::Storage {
            continue;
        }
        let ce = node_id.parse().ok().and_then(|id| usage.get(&id));
        match ce.map(StorageNodeChunkEngineUsage::polling_status) {
            Some("CURRENT") => summary.current_nodes += 1,
            Some("STALE") => summary.stale_nodes += 1,
            _ => {
                summary.unavailable_nodes += 1;
                continue;
            }
        }
        if let Some(ce) = ce {
            summary.reported_disks += ce.disks.len();
            summary.failed_disks += ce.disks.iter().filter(|disk| disk.disk_error).count();
        }
    }
    summary
}

/// Majority disk media type across the cached `spaceInfo` samples of the
/// cluster's visible storage nodes; `None` when media types are not reported.
pub fn space_media_majority(
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> Option<hf3fs_client::DiskMediaType> {
    crate::components::majority_disk_media(
        space_info
            .values()
            .flat_map(|sample| sample.disks.iter())
            .map(|disk| disk.media_type),
    )
}

/// Media type of the disk at `disk_index` position in a storage node's latest
/// `spaceInfo` sample; `Unknown` when the node or disk is not reported.
pub fn disk_media_at(
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    node_id: u32,
    disk_index: u32,
) -> hf3fs_client::DiskMediaType {
    space_info
        .get(&node_id)
        .and_then(|sample| sample.disks.get(disk_index as usize))
        .map(|disk| disk.media_type)
        .unwrap_or(hf3fs_client::DiskMediaType::Unknown)
}

#[cfg(test)]
mod disk_error_tests {
    use super::*;
    use hf3fs_client::{
        ChunkEngineUsagePerDisk, ChunkEngineUsageRsp, NodeInfo, NodeType, RoutingInfo,
    };

    #[test]
    fn disk_media_at_reads_the_space_info_disk_position() {
        let space = HashMap::from([(
            7u32,
            StorageNodeSpaceInfo {
                disks: vec![
                    hf3fs_client::SpaceInfo {
                        media_type: hf3fs_client::DiskMediaType::SSD,
                        ..Default::default()
                    },
                    hf3fs_client::SpaceInfo {
                        media_type: hf3fs_client::DiskMediaType::HDD,
                        ..Default::default()
                    },
                ],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        assert_eq!(
            disk_media_at(&space, 7, 0),
            hf3fs_client::DiskMediaType::SSD
        );
        assert_eq!(
            disk_media_at(&space, 7, 1),
            hf3fs_client::DiskMediaType::HDD
        );
        assert_eq!(
            disk_media_at(&space, 7, 2),
            hf3fs_client::DiskMediaType::Unknown
        );
        assert_eq!(
            disk_media_at(&space, 8, 0),
            hf3fs_client::DiskMediaType::Unknown
        );
    }

    fn failed_usage() -> StorageNodeChunkEngineUsage {
        StorageNodeChunkEngineUsage {
            disks: vec![ChunkEngineUsagePerDisk {
                disk_error: true,
                ..Default::default()
            }],
            fetched_at: "last success".into(),
            last_error: None,
        }
    }

    fn poll_error() -> hf3fs_client::ClientError {
        hf3fs_client::ClientError::Rpc {
            code: 1,
            error_type: "unavailable".into(),
            msg: "poll failed".into(),
        }
    }

    #[test]
    fn polling_failure_preserves_disk_errors_until_next_success() {
        let mut usage = failed_usage();
        usage.record_result(Err(poll_error()), "failed poll");
        assert_eq!(usage.polling_status(), "STALE");
        assert_eq!(usage.fetched_at, "last success");
        assert!(usage.disks[0].disk_error);

        usage.record_result(
            Ok(ChunkEngineUsageRsp {
                disks: vec![ChunkEngineUsagePerDisk::default()],
            }),
            "new success",
        );
        assert_eq!(usage.polling_status(), "CURRENT");
        assert_eq!(usage.fetched_at, "new success");
        assert!(!usage.disks[0].disk_error);

        let mut unavailable = StorageNodeChunkEngineUsage::default();
        unavailable.record_result(Err(poll_error()), "failed poll");
        assert_eq!(unavailable.polling_status(), "UNAVAILABLE");
        assert!(unavailable.fetched_at.is_empty());
    }

    #[test]
    fn summary_counts_disks_and_coverage_only_for_visible_storage_nodes() {
        let mut info = RoutingInfo::default();
        for id in 1..=5 {
            info.nodes.insert(
                id.to_string(),
                NodeInfo {
                    node_type: NodeType::Storage,
                    ..Default::default()
                },
            );
        }
        info.nodes.insert("6".into(), NodeInfo::default());
        let mut current = failed_usage();
        current.disks.push(ChunkEngineUsagePerDisk::default());
        let mut stale = failed_usage();
        stale.last_error = Some("heartbeat failed".into());
        let usage = HashMap::from([
            (1, current),
            (2, stale),
            (4, StorageNodeChunkEngineUsage::default()),
            (
                5,
                StorageNodeChunkEngineUsage {
                    fetched_at: "empty success".into(),
                    ..Default::default()
                },
            ),
            (6, failed_usage()), // Non-storage node.
            (7, failed_usage()), // Removed or filtered storage node.
        ]);
        assert_eq!(
            summarize_disk_errors(&info, &usage),
            DiskErrorSummary {
                failed_disks: 2,
                reported_disks: 3,
                current_nodes: 2,
                stale_nodes: 1,
                unavailable_nodes: 2,
            }
        );
    }

    #[tokio::test]
    async fn disk_alert_api_uses_cached_counts_and_current_prod_configuration() {
        use axum::response::IntoResponse;
        use std::sync::{atomic::AtomicU64, Arc};

        let unique = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let data_dir = std::env::temp_dir().join(format!(
            "hf3fs-webui-disk-alerts-{}-{unique}",
            std::process::id()
        ));
        let app = AppState::new(data_dir.to_str().unwrap()).await;
        for name in ["prod", "test"] {
            app.add_cluster(name, "", "", "", "", "", "").await.unwrap();
        }
        let mut config = app.load_config().await;
        config.clusters[1].is_test = true;
        app.save_config(&config).await;

        // Re-open to initialize both cache entries without invoking any cluster RPC.
        drop(app);
        let app = AppState::new(data_dir.to_str().unwrap()).await;
        let initial = app.get_disk_alerts(None, None).await;
        assert!(initial.reset);
        for name in ["prod", "test"] {
            {
                let mut caches = app.caches.write().await;
                let cache = caches.get_mut(name).unwrap();
                let mut info = RoutingInfo::default();
                info.nodes.insert(
                    "1".into(),
                    NodeInfo {
                        node_type: NodeType::Storage,
                        ..Default::default()
                    },
                );
                cache.info = Some(info);
                cache.health = std::sync::OnceLock::new();
                let mut usage = failed_usage();
                usage.disks[0].disk_error = false;
                cache.chunk_engine_usage.insert(1, usage);
            }
            app.record_disk_alerts(name).await;
            app.caches
                .write()
                .await
                .get_mut(name)
                .unwrap()
                .chunk_engine_usage
                .get_mut(&1)
                .unwrap()
                .disks[0]
                .disk_error = true;
            app.record_disk_alerts(name).await;
        }

        let wrapped = Arc::new(crate::context::WrappedState {
            app,
            base_path: "/prefix".into(),
            refresh_interval_secs: Arc::new(AtomicU64::new(3)),
            api_tokens: Vec::new(),
        });
        let params = serde_json::from_value(serde_json::json!({
            "instance": initial.instance,
            "after": initial.cursor,
        }))
        .unwrap();
        let response = crate::handlers::handle_disk_alerts(
            axum::extract::State(Arc::clone(&wrapped)),
            axum::extract::Query(params),
        )
        .await
        .into_response();
        assert_eq!(response.status(), axum::http::StatusCode::OK);
        assert_eq!(
            response.headers()[axum::http::header::CACHE_CONTROL],
            "no-store"
        );
        let body = axum::body::to_bytes(response.into_body(), 4096)
            .await
            .unwrap();
        let response: serde_json::Value = serde_json::from_slice(&body).unwrap();
        assert_eq!(response["reset"], false);
        assert_eq!(response["events"].as_array().unwrap().len(), 1);
        assert_eq!(response["events"][0]["cluster"], "prod");
        assert_eq!(response["events"][0]["previous_count"], 0);
        assert_eq!(response["events"][0]["count"], 1);
        assert_eq!(response["events"][0]["current_nodes"], 1);

        // A temporarily incomplete config write must not erase the journal or baseline.
        tokio::fs::write(wrapped.app.config_path(), "invalid toml [")
            .await
            .unwrap();
        let response = wrapped
            .app
            .get_disk_alerts(Some(&initial.instance), Some(0))
            .await;
        assert_eq!(response.events.len(), 1);
        assert_eq!(response.cursor, 1);
        wrapped.app.refresh_all_clusters().await;
        wrapped.app.record_disk_alerts("prod").await;
        wrapped.app.save_config(&config).await;
        wrapped
            .app
            .caches
            .write()
            .await
            .get_mut("prod")
            .unwrap()
            .chunk_engine_usage
            .get_mut(&1)
            .unwrap()
            .disks
            .push(ChunkEngineUsagePerDisk {
                disk_error: true,
                ..Default::default()
            });
        wrapped.app.record_disk_alerts("prod").await;
        let response = wrapped
            .app
            .get_disk_alerts(Some(&initial.instance), Some(1))
            .await;
        assert_eq!(response.events.len(), 1);
        assert_eq!(response.events[0].previous_count, 1);
        assert_eq!(response.events[0].count, 2);

        // A direct config edit must hide prior events immediately, without a refresh.
        config.clusters[0].is_test = true;
        wrapped.app.save_config(&config).await;
        let response = wrapped
            .app
            .get_disk_alerts(Some(&initial.instance), Some(0))
            .await;
        assert!(!response.reset);
        assert!(response.events.is_empty());
        config.clusters[0].is_test = false;
        wrapped.app.save_config(&config).await;
        wrapped.app.record_disk_alerts("prod").await;
        assert!(wrapped
            .app
            .get_disk_alerts(Some(&initial.instance), Some(0))
            .await
            .events
            .is_empty());

        drop(wrapped);
        std::fs::remove_dir_all(data_dir).unwrap();
    }
}

// ---------------------------------------------------------------------------
// Config file types (config.toml)
// ---------------------------------------------------------------------------

#[derive(serde::Serialize, serde::Deserialize)]
struct AppConfig {
    #[serde(default)]
    auth: AuthConfig,
    #[serde(default = "default_refresh_interval")]
    refresh_interval_secs: u64,
    /// All registered clusters.  This is the sole authoritative source;
    /// no cluster data is stored in SQLite.
    #[serde(default)]
    clusters: Vec<ClusterConfig>,
}

/// A single cluster entry as stored in config.toml.
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
struct ClusterConfig {
    name: String,
    #[serde(default)]
    endpoints: Vec<String>,
    #[serde(default)]
    auth_token: String,
    /// HTTP token for components other than mgmtd. Empty falls back to auth_token.
    #[serde(default, skip_serializing_if = "String::is_empty")]
    secondary_auth_token: String,
    /// Token used for MetaSerde requests (meta service uses a separate auth token).
    /// If empty, meta queries (inode lookup) will be skipped.
    #[serde(default)]
    meta_token: String,
    /// Nodes to hide from the UI. Maps node id (as a string) to the node's
    /// hostname. A node is hidden only when BOTH its id and hostname match an
    /// entry. Applied to node-listing pages (Nodes / Disks / GC / Dashboard /
    /// Configs) and the corresponding node detail pages.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    filter_nodes: BTreeMap<String, String>,
    /// Whether this is a test cluster. Non-test clusters are listed before
    /// test clusters in the cluster selector dropdown.
    #[serde(default)]
    is_test: bool,
    /// Chains whose id (as a decimal string) starts with this prefix are hidden
    /// and not counted. Empty means no chain filtering.
    #[serde(default)]
    chain_filter_prefix: String,
    /// Targets whose id (as a decimal string) starts with this prefix are hidden
    /// and not counted. Empty means no target filtering.
    #[serde(default)]
    target_filter_prefix: String,
}

#[derive(Default, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
struct AuthConfig {
    /// Optional Logto / OpenID Connect single sign-on configuration. When
    /// absent or disabled the WebUI is public (all pages and management
    /// actions are reachable without authentication).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    sso: Option<SsoConfig>,
    /// Static bearer tokens accepted by the `/api/*` JSON endpoints when SSO is
    /// disabled. When non-empty, every API request must present
    /// `Authorization: Bearer <one of these tokens>`; when empty, API access
    /// follows the deployment-wide policy (public when SSO is disabled, SSO
    /// gated when enabled). Configure with the `HF3FS_WEBUI_API_TOKENS`
    /// environment variable (comma separated) to avoid storing tokens in
    /// config.toml. Read once at startup.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    api_tokens: Vec<String>,
}

/// Logto / OIDC single sign-on configuration (`[auth.sso]` in config.toml).
///
/// When `enabled = true`, every page except the OIDC callback and the SSO
/// entry points requires a valid SSO session. The SSO session is the only
/// authentication layer: there is no separate admin password.
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SsoConfig {
    /// Master switch. Requires a restart to take effect.
    #[serde(default)]
    pub enabled: bool,
    /// OIDC issuer, e.g. `https://sso.example.com/oidc` (the Discovery
    /// document is fetched from `<issuer>/.well-known/openid-configuration`).
    #[serde(default)]
    pub issuer: String,
    /// OIDC client id of the "Traditional Web" application in Logto.
    #[serde(default)]
    pub client_id: String,
    /// OIDC client secret. It may also be supplied at runtime through the
    /// `HF3FS_WEBUI_SSO_CLIENT_SECRET` environment variable, which takes
    /// precedence and is never written back to config.toml.
    #[serde(default)]
    pub client_secret: String,
    /// Exact redirect URI registered for the application in Logto, including
    /// the deployment's base path, e.g.
    /// `https://host/base/callback`.
    #[serde(default)]
    pub redirect_uri: String,
    /// Scopes requested from the identity provider.
    #[serde(default = "default_sso_scopes")]
    pub scopes: Vec<String>,
    /// Optional allow-list. Each entry is compared (case-insensitively)
    /// against the user's email, username and OIDC subject. Empty means the
    /// identity provider decides who may sign in (e.g. Logto application
    /// access control).
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub allowed_users: Vec<String>,
    /// Optional role requirement. When non-empty the user must hold at least
    /// one of these roles (from the ID token / userinfo `roles` claim).
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub required_roles: Vec<String>,
    /// Accept `Authorization: Bearer <access token>` requests in addition to
    /// browser sessions (for scripts / CI). Tokens, typically obtained by
    /// exchanging a Logto personal access token, are validated through the
    /// tenant's introspection endpoint and do not create a session cookie.
    #[serde(default)]
    pub bearer_auth: bool,
    /// Optional scopes a bearer access token must carry.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub bearer_required_scopes: Vec<String>,
    /// Optional API-resource identifier required as the audience of JWT bearer
    /// access tokens (used by the PAT token-exchange flow when it requests a
    /// `resource`). Opaque tokens are not affected.
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub bearer_audience: String,
    /// SSO session lifetime in seconds.
    #[serde(default = "default_sso_session_ttl")]
    pub session_ttl_secs: u64,
    /// Mark the session cookie `Secure`. Keep enabled when the WebUI is
    /// served over HTTPS (the normal case).
    #[serde(default = "default_true")]
    pub cookie_secure: bool,
    /// Optional post-logout redirect URI registered in Logto. When set, the
    /// Logto end-session endpoint is used on sign-out instead of just
    /// clearing the local session.
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub post_logout_redirect_uri: String,
}

fn default_sso_scopes() -> Vec<String> {
    vec![
        "openid".to_string(),
        "profile".to_string(),
        "email".to_string(),
        "roles".to_string(),
    ]
}

fn default_sso_session_ttl() -> u64 {
    12 * 60 * 60
}

fn default_true() -> bool {
    true
}

fn default_refresh_interval() -> u64 {
    3
}

impl Default for AppConfig {
    fn default() -> Self {
        Self {
            auth: AuthConfig {
                sso: None,
                api_tokens: Vec::new(),
            },
            refresh_interval_secs: default_refresh_interval(),
            clusters: Vec::new(),
        }
    }
}

// ---------------------------------------------------------------------------
// ClusterInfo — the public view of a cluster, derived from config.toml
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
pub struct ClusterInfo {
    pub name: String,
    pub endpoints: Vec<String>,
    pub auth_token: String,
    pub secondary_auth_token: String,
    pub meta_token: String,
    /// Nodes to hide from the UI (see `ClusterConfig::filter_nodes`).
    pub filter_nodes: BTreeMap<String, String>,
    /// Whether this is a test cluster.
    pub is_test: bool,
    /// Chains whose id starts with this prefix are hidden (see
    /// `ClusterConfig::chain_filter_prefix`).
    pub chain_filter_prefix: String,
    /// Targets whose id starts with this prefix are hidden (see
    /// `ClusterConfig::target_filter_prefix`).
    pub target_filter_prefix: String,
}

impl ClusterInfo {
    fn from_config(cfg: &ClusterConfig) -> Self {
        Self {
            name: cfg.name.clone(),
            endpoints: cfg.endpoints.clone(),
            auth_token: cfg.auth_token.clone(),
            secondary_auth_token: cfg.secondary_auth_token.clone(),
            meta_token: cfg.meta_token.clone(),
            filter_nodes: cfg.filter_nodes.clone(),
            is_test: cfg.is_test,
            chain_filter_prefix: cfg.chain_filter_prefix.clone(),
            target_filter_prefix: cfg.target_filter_prefix.clone(),
        }
    }

    /// HTTP authentication for components other than mgmtd.
    pub fn node_auth_token(&self) -> &str {
        if self.secondary_auth_token.is_empty() {
            &self.auth_token
        } else {
            &self.secondary_auth_token
        }
    }
}

// ---------------------------------------------------------------------------
// GcNodeDiskStatus — per-GC-worker-node cached getDiskStatus results
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
pub struct GcNodeDiskStatus {
    pub disks: Vec<hf3fs_client::GcDiskStatus>,
    pub fetched_at: String,
    pub last_error: Option<String>,
}

// ---------------------------------------------------------------------------
// CachedClusterData — per-cluster cached routing info (keyed by cluster name)
// ---------------------------------------------------------------------------

pub struct CachedClusterData {
    pub info: Option<hf3fs_client::RoutingInfo>,
    /// When the current routing info version was first observed.
    pub version_since: String,
    /// When the last successful refresh completed (regardless of version change).
    pub last_success: Option<std::time::Instant>,
    pub last_success_str: String,
    /// When the last refresh attempt happened (success or failure).
    pub last_attempt: String,
    /// Error message from the most recent failed attempt, if any.
    pub last_error: Option<String>,
    /// Per-chain version snapshot: chain_id -> chain_version (used to detect changes).
    pub chain_versions: HashMap<u32, u32>,
    /// Cached SpaceInfo results for storage nodes: node_id -> StorageNodeSpaceInfo.
    pub space_info: HashMap<u32, StorageNodeSpaceInfo>,
    /// Cached chunk engine usage per storage node: node_id -> usage.
    pub chunk_engine_usage: HashMap<u32, StorageNodeChunkEngineUsage>,
    /// Cached client sessions from listClientSessions RPC.
    pub client_sessions: Option<hf3fs_client::ListClientSessionsRsp>,
    /// Cached getDiskStatus results from GC worker nodes: node_id -> GcNodeDiskStatus.
    pub gc_disk_status: HashMap<u32, GcNodeDiskStatus>,
    /// Derived chain status index for `info`. Computed lazily on first use and
    /// reset whenever a new routing-info snapshot is stored, so the expensive
    /// EC-group pass runs once per snapshot instead of once per request.
    health: std::sync::OnceLock<crate::chain_health::ChainHealth>,
    /// Cluster-wide index of GC chain scan data aggregated across all GC workers.
    /// key: chain_id — value: the GcChainSummary with the largest total_size seen.
    /// Head targets provide real size data; non-head entries appear with total_size=0
    /// until the chain's head GC worker has scanned it.
    pub gc_chain_index: HashMap<u32, hf3fs_client::GcChainSummary>,
    /// Latest rendered META config snapshot (balanced-chain-allocator space
    /// thresholds for the dashboard Space column). Refreshed at most once per
    /// `meta_config::META_CONFIG_TTL`.
    pub meta_config: Option<crate::meta_config::MetaConfigSnapshot>,
    /// Latest rendered Storage config snapshot with the per-disk QoS rules
    /// (`server.storage.user_qos.disk_rules`). Refreshed at most once per
    /// `qos_config::QOS_CONFIG_TTL`.
    pub storage_qos_config: Option<crate::qos_config::QosConfigSnapshot>,
}

impl CachedClusterData {
    /// Derived chain status index for the current snapshot. Rebuilt lazily on
    /// first use after a new routing-info snapshot is stored (not only after a
    /// version change: the index also derives syncing recovery progress from
    /// the hot `used_size` fields, which do not bump the version), so
    /// list/detail requests do not rescan the EC chain tables.
    pub fn chain_health(&self) -> Option<&crate::chain_health::ChainHealth> {
        let info = self.info.as_ref()?;
        Some(
            self.health
                .get_or_init(|| crate::chain_health::ChainHealth::from_routing_info(info)),
        )
    }
}

// ---------------------------------------------------------------------------
// AppState
// ---------------------------------------------------------------------------

pub struct AppState {
    pub data_dir: String,
    db: tokio_rusqlite::Connection,
    /// In-memory cache keyed by cluster name.
    pub caches: tokio::sync::RwLock<HashMap<String, CachedClusterData>>,
    /// Serializes refresh passes and cluster edits while retaining inter-cluster parallelism.
    refresh_lock: tokio::sync::Mutex<()>,
    disk_alerts: tokio::sync::Mutex<DiskAlertJournal>,
    /// Shared HTTP client reused by all node-level RPC calls.
    ///
    /// `reqwest::Client` is `Arc`-wrapped internally so cloning is free.
    /// Sharing a single instance across all concurrent requests avoids
    /// creating per-request connection pools, which is the root cause of
    /// the memory leak when polling hundreds of storage nodes every few seconds.
    pub http: reqwest::Client,
    /// Logto / OpenID Connect SSO runtime: OIDC discovery cache, signing-key
    /// cache and in-memory user sessions. Disabled unless `[auth.sso]` has
    /// `enabled = true` in config.toml.
    pub sso: crate::sso::SsoRuntime,
}

impl AppState {
    /// Initialise the application state asynchronously.
    ///
    /// 1. Create `data_dir` if it does not exist.
    /// 2. Load or create `config.toml` with defaults.
    /// 3. Open (or create) the SQLite database — only the `chain_history`
    ///    table is kept; all cluster config lives in config.toml.
    /// 4. Initialise the in-memory cache from config.toml clusters.
    pub async fn new(data_dir: &str) -> Self {
        let dir = PathBuf::from(data_dir);
        tokio::fs::create_dir_all(&dir)
            .await
            .expect("failed to create data directory");

        // Ensure config.toml exists with defaults.
        let config_path = dir.join("config.toml");
        if !config_path.exists() {
            let default_cfg = AppConfig::default();
            let toml_str =
                toml::to_string_pretty(&default_cfg).expect("failed to serialize default config");
            tokio::fs::write(&config_path, toml_str)
                .await
                .expect("failed to write default config.toml");
        }

        // Open SQLite database (only used for chain_history).
        let db_path = dir.join("hf3fs-webui.db");
        let db = tokio_rusqlite::Connection::open(&db_path)
            .await
            .expect("failed to open SQLite database");

        // Create / migrate schema.
        //
        // The `cluster_name TEXT` column replaces the old `cluster_id INTEGER`
        // foreign key.  If the database was created by an older version of the
        // application we detect the old schema and migrate it in-place:
        //   1. Rename the old table.
        //   2. Create the new table.
        //   3. Copy rows, resolving cluster_id → name via the old clusters table.
        //   4. Rebuild the index.
        //   5. Drop the old table (and the now-unused clusters table).
        db.call(|conn| {
            // Detect whether chain_history already exists and which schema it uses.
            let has_cluster_name: bool = conn
                .query_row(
                    "SELECT COUNT(*) FROM pragma_table_info('chain_history') WHERE name='cluster_name'",
                    [],
                    |row| row.get::<_, i64>(0),
                )
                .unwrap_or(0) > 0;

            let table_exists: bool = conn
                .query_row(
                    "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='chain_history'",
                    [],
                    |row| row.get::<_, i64>(0),
                )
                .unwrap_or(0) > 0;

            if table_exists && !has_cluster_name {
                // Old schema detected — migrate.
                eprintln!("[INFO] Migrating chain_history schema: cluster_id -> cluster_name");
                conn.execute_batch(
                    "ALTER TABLE chain_history RENAME TO chain_history_old;

                     CREATE TABLE chain_history (
                         id            INTEGER PRIMARY KEY AUTOINCREMENT,
                         cluster_name  TEXT NOT NULL,
                         chain_id      INTEGER NOT NULL,
                         chain_version INTEGER NOT NULL,
                         targets_json  TEXT NOT NULL DEFAULT '[]',
                         recorded_at   TEXT NOT NULL DEFAULT (datetime('now', 'localtime'))
                     );

                     INSERT INTO chain_history (id, cluster_name, chain_id, chain_version, targets_json, recorded_at)
                     SELECT h.id, COALESCE(c.name, CAST(h.cluster_id AS TEXT)),
                            h.chain_id, h.chain_version, h.targets_json, h.recorded_at
                     FROM chain_history_old h
                     LEFT JOIN clusters c ON c.id = h.cluster_id;

                     DROP INDEX IF EXISTS idx_chain_history_lookup;
                     CREATE INDEX idx_chain_history_lookup
                         ON chain_history (cluster_name, chain_id, recorded_at DESC);

                     DROP TABLE chain_history_old;",
                )
                .map_err(tokio_rusqlite::Error::Rusqlite)?;
                eprintln!("[INFO] chain_history migration complete");
            } else if !table_exists {
                // Fresh install — create new schema directly.
                conn.execute_batch(
                    "CREATE TABLE chain_history (
                         id            INTEGER PRIMARY KEY AUTOINCREMENT,
                         cluster_name  TEXT NOT NULL,
                         chain_id      INTEGER NOT NULL,
                         chain_version INTEGER NOT NULL,
                         targets_json  TEXT NOT NULL DEFAULT '[]',
                         recorded_at   TEXT NOT NULL DEFAULT (datetime('now', 'localtime'))
                     );
                     CREATE INDEX idx_chain_history_lookup
                         ON chain_history (cluster_name, chain_id, recorded_at DESC);",
                )
                .map_err(tokio_rusqlite::Error::Rusqlite)?;
            }
            // Also upgrade existing databases: the lookup index starts with
            // cluster_name/chain_id and cannot efficiently find expired rows globally.
            conn.execute_batch(
                "CREATE INDEX IF NOT EXISTS idx_chain_history_recorded_at
                     ON chain_history (recorded_at);",
            )
            .map_err(tokio_rusqlite::Error::Rusqlite)?;
            Ok(())
        })
        .await
        .expect("failed to create/migrate database schema");

        // Load clusters from config.toml and initialise the in-memory cache.
        // A parse error is fatal: silently falling back to defaults could
        // disable an enabled SSO gate.
        let config = match Self::load_config_checked(&config_path).await {
            Ok(config) => config,
            Err(err) => {
                eprintln!("Error: {err}");
                std::process::exit(1);
            }
        };

        // Build the SSO runtime. Invalid `[auth.sso]` settings are fatal so a
        // typo cannot silently leave the WebUI without the configured gate.
        let sso = match crate::sso::SsoRuntime::new(config.auth.sso.clone()) {
            Ok(sso) => sso,
            Err(err) => {
                eprintln!("Error: invalid [auth.sso] configuration: {err}");
                std::process::exit(1);
            }
        };
        let mut caches = HashMap::new();
        for cfg in &config.clusters {
            let cluster_name = cfg.name.clone();
            let chain_versions: HashMap<u32, u32> = db
                .call(move |conn| {
                    let mut versions = HashMap::new();
                    let sql = "
                        SELECT chain_id, chain_version
                        FROM chain_history
                        WHERE cluster_name = ?1
                        AND (chain_id, recorded_at) IN (
                            SELECT chain_id, MAX(recorded_at)
                            FROM chain_history
                            WHERE cluster_name = ?1
                            GROUP BY chain_id
                        )";
                    let mut stmt = conn.prepare(sql).map_err(tokio_rusqlite::Error::Rusqlite)?;
                    let rows = stmt
                        .query_map(rusqlite::params![cluster_name], |row| {
                            Ok((row.get::<_, i64>(0)? as u32, row.get::<_, i64>(1)? as u32))
                        })
                        .map_err(tokio_rusqlite::Error::Rusqlite)?;
                    for row in rows.flatten() {
                        versions.insert(row.0, row.1);
                    }
                    Ok(versions)
                })
                .await
                .unwrap_or_default();

            caches.insert(
                cfg.name.clone(),
                CachedClusterData {
                    info: None,
                    version_since: String::new(),
                    last_success: None,
                    last_success_str: String::new(),
                    last_attempt: String::new(),
                    last_error: None,
                    chain_versions,
                    space_info: HashMap::new(),
                    client_sessions: None,
                    gc_disk_status: HashMap::new(),
                    gc_chain_index: HashMap::new(),
                    chunk_engine_usage: HashMap::new(),
                    meta_config: None,
                    storage_qos_config: None,
                    health: std::sync::OnceLock::new(),
                },
            );
        }

        let http = reqwest::Client::builder()
            .no_proxy()
            .timeout(std::time::Duration::from_secs(5))
            .build()
            .expect("failed to build shared reqwest client");

        Self {
            data_dir: data_dir.to_string(),
            db,
            caches: tokio::sync::RwLock::new(caches),
            refresh_lock: tokio::sync::Mutex::new(()),
            disk_alerts: tokio::sync::Mutex::new(DiskAlertJournal::new()),
            http,
            sso,
        }
    }

    // -----------------------------------------------------------------------
    // Config helpers
    // -----------------------------------------------------------------------

    fn config_path(&self) -> PathBuf {
        PathBuf::from(&self.data_dir).join("config.toml")
    }

    async fn load_config_checked(path: &std::path::Path) -> Result<AppConfig, String> {
        let content = tokio::fs::read_to_string(path)
            .await
            .map_err(|err| format!("failed to read {}: {err}", path.display()))?;
        toml::from_str(&content).map_err(|err| format!("failed to parse {}: {err}", path.display()))
    }

    /// Current configuration, re-read from config.toml on every call.
    ///
    /// Startup uses [`Self::load_config_checked`] and refuses to run on a
    /// parse error; runtime reloads keep the historical fallback to defaults
    /// so a corrupted file cannot crash a running server (the error is
    /// logged).
    async fn load_config(&self) -> AppConfig {
        match Self::load_config_checked(&self.config_path()).await {
            Ok(config) => config,
            Err(err) => {
                eprintln!("[ERROR] {err}; using built-in defaults");
                AppConfig::default()
            }
        }
    }

    async fn save_config(&self, cfg: &AppConfig) {
        let path = self.config_path();
        let toml_str = toml::to_string_pretty(cfg).expect("failed to serialize config");
        tokio::fs::write(&path, toml_str)
            .await
            .expect("failed to write config.toml");
    }

    // -----------------------------------------------------------------------
    // Cluster CRUD — backed entirely by config.toml
    // -----------------------------------------------------------------------

    pub async fn list_clusters(&self) -> Vec<ClusterInfo> {
        self.load_config()
            .await
            .clusters
            .iter()
            .map(ClusterInfo::from_config)
            .collect()
    }

    pub async fn get_cluster_by_name(&self, name: &str) -> Option<ClusterInfo> {
        let name = name.to_string();
        self.load_config()
            .await
            .clusters
            .iter()
            .find(|c| c.name == name)
            .map(ClusterInfo::from_config)
    }

    /// Add a new cluster.  Returns an error string if the name is already taken.
    #[allow(clippy::too_many_arguments)]
    pub async fn add_cluster(
        &self,
        name: &str,
        endpoint1: &str,
        endpoint2: &str,
        endpoint3: &str,
        auth_token: &str,
        secondary_auth_token: &str,
        meta_token: &str,
    ) -> Result<(), String> {
        let _refresh = self.refresh_lock.lock().await;
        let mut cfg = self.load_config().await;
        if cfg.clusters.iter().any(|c| c.name == name) {
            return Err(format!("cluster '{name}' already exists"));
        }
        let endpoints: Vec<String> = [endpoint1, endpoint2, endpoint3]
            .iter()
            .filter(|s| !s.is_empty())
            .map(|s| s.to_string())
            .collect();
        cfg.clusters.push(ClusterConfig {
            name: name.to_string(),
            endpoints,
            auth_token: auth_token.to_string(),
            secondary_auth_token: secondary_auth_token.to_string(),
            meta_token: meta_token.to_string(),
            filter_nodes: BTreeMap::new(),
            is_test: false,
            chain_filter_prefix: String::new(),
            target_filter_prefix: String::new(),
        });
        self.save_config(&cfg).await;
        self.disk_alerts.lock().await.forget_cluster(name);
        Ok(())
    }

    /// Update an existing cluster identified by its current name.
    /// A missing secondary token preserves its value; an empty one clears it.
    #[allow(clippy::too_many_arguments)]
    pub async fn update_cluster(
        &self,
        old_name: &str,
        new_name: &str,
        endpoint1: &str,
        endpoint2: &str,
        endpoint3: &str,
        auth_token: &str,
        secondary_auth_token: Option<&str>,
        meta_token: &str,
    ) -> Result<(), String> {
        let _refresh = self.refresh_lock.lock().await;
        let mut cfg = self.load_config().await;
        let pos = cfg
            .clusters
            .iter()
            .position(|c| c.name == old_name)
            .ok_or_else(|| format!("cluster '{old_name}' not found"))?;

        // If the name changed, make sure the new name is not already taken.
        if old_name != new_name && cfg.clusters.iter().any(|c| c.name == new_name) {
            return Err(format!("cluster '{new_name}' already exists"));
        }

        let endpoints: Vec<String> = [endpoint1, endpoint2, endpoint3]
            .iter()
            .filter(|s| !s.is_empty())
            .map(|s| s.to_string())
            .collect();

        // If meta_token is blank, keep the existing value.
        let resolved_meta_token = if meta_token.is_empty() {
            cfg.clusters[pos].meta_token.clone()
        } else {
            meta_token.to_string()
        };
        let resolved_secondary_auth_token = secondary_auth_token
            .unwrap_or(&cfg.clusters[pos].secondary_auth_token)
            .to_string();
        // The node / chain / target filters are only configured via config.toml
        // (no settings UI), so preserve them across edits made through the
        // settings page.
        let filter_nodes = cfg.clusters[pos].filter_nodes.clone();
        let is_test = cfg.clusters[pos].is_test;
        let chain_filter_prefix = cfg.clusters[pos].chain_filter_prefix.clone();
        let target_filter_prefix = cfg.clusters[pos].target_filter_prefix.clone();
        cfg.clusters[pos] = ClusterConfig {
            name: new_name.to_string(),
            endpoints,
            auth_token: auth_token.to_string(),
            secondary_auth_token: resolved_secondary_auth_token,
            meta_token: resolved_meta_token,
            filter_nodes,
            is_test,
            chain_filter_prefix,
            target_filter_prefix,
        };
        self.save_config(&cfg).await;

        // If the name changed, migrate the in-memory cache entry.
        if old_name != new_name {
            let mut caches = self.caches.write().await;
            if let Some(entry) = caches.remove(old_name) {
                caches.insert(new_name.to_string(), entry);
            }
        }

        // An edited endpoint may refer to a different cluster; establish a fresh baseline.
        let mut alerts = self.disk_alerts.lock().await;
        alerts.forget_cluster(old_name);
        alerts.forget_cluster(new_name);

        Ok(())
    }

    /// Delete a cluster by name.
    pub async fn delete_cluster(&self, name: &str) -> Result<(), String> {
        let _refresh = self.refresh_lock.lock().await;
        let mut cfg = self.load_config().await;
        let pos = cfg
            .clusters
            .iter()
            .position(|c| c.name == name)
            .ok_or_else(|| format!("cluster '{name}' not found"))?;
        cfg.clusters.remove(pos);
        self.save_config(&cfg).await;

        self.caches.write().await.remove(name);
        self.disk_alerts.lock().await.forget_cluster(name);
        Ok(())
    }

    // -----------------------------------------------------------------------
    // Chain history persistence (SQLite)
    // -----------------------------------------------------------------------

    /// Clean up on startup and then hourly, independently of cluster refreshes.
    pub async fn run_chain_history_cleanup(&self) {
        loop {
            // Match recorded_at's local wall-clock format and keep one cutoff
            // throughout the pass, even if catching up takes multiple batches.
            let cutoff = (chrono::Local::now().naive_local()
                - chrono::Duration::days(CHAIN_HISTORY_RETENTION_DAYS))
            .format("%Y-%m-%d %H:%M:%S")
            .to_string();
            match self.cleanup_chain_history_before(cutoff.clone()).await {
                Ok(deleted) if deleted > 0 => {
                    eprintln!(
                        "[INFO] Cleaned up {deleted} chain history records older than {cutoff}"
                    );
                }
                Ok(_) => {}
                Err(e) => eprintln!("[WARN] failed to clean up chain history: {e}"),
            }
            tokio::time::sleep(CHAIN_HISTORY_CLEANUP_INTERVAL).await;
        }
    }

    async fn cleanup_chain_history_before(&self, cutoff: String) -> tokio_rusqlite::Result<usize> {
        let mut total_deleted = 0;
        loop {
            let batch_cutoff = cutoff.clone();
            // Each call commits one bounded batch, releasing the database worker
            // and SQLite write lock between batches for readers and new history.
            let deleted = self
                .db
                .call(move |conn| {
                    conn.execute(
                        "DELETE FROM chain_history WHERE id IN (
                             SELECT id FROM chain_history
                             WHERE recorded_at < ?1
                             ORDER BY recorded_at
                             LIMIT ?2
                         )",
                        rusqlite::params![batch_cutoff, CHAIN_HISTORY_CLEANUP_BATCH_SIZE as i64],
                    )
                    .map_err(tokio_rusqlite::Error::Rusqlite)
                })
                .await?;
            total_deleted += deleted;
            if deleted < CHAIN_HISTORY_CLEANUP_BATCH_SIZE {
                return Ok(total_deleted);
            }
            tokio::time::sleep(std::time::Duration::from_millis(50)).await;
        }
    }

    /// Batch record multiple chain history events in a single transaction.
    pub async fn record_chain_history_batch(
        &self,
        records: Vec<(String, u32, u32, Vec<ChainTargetSnapshot>, String)>,
    ) {
        if records.is_empty() {
            return;
        }
        if let Err(e) = self
            .db
            .call(move |conn| {
                let tx = conn
                    .transaction()
                    .map_err(tokio_rusqlite::Error::Rusqlite)?;
                {
                    let mut stmt = tx
                        .prepare(
                            "INSERT INTO chain_history \
                             (cluster_name, chain_id, chain_version, targets_json, recorded_at) \
                             VALUES (?1, ?2, ?3, ?4, ?5)",
                        )
                        .map_err(tokio_rusqlite::Error::Rusqlite)?;

                    for (cluster_name, chain_id, chain_version, targets, recorded_at) in &records {
                        let targets_json =
                            serde_json::to_string(targets).unwrap_or_else(|_| "[]".to_string());
                        if let Err(e) = stmt.execute(rusqlite::params![
                            cluster_name,
                            chain_id,
                            chain_version,
                            targets_json,
                            recorded_at
                        ]) {
                            eprintln!("[WARN] failed to record chain history in batch: {e}");
                        }
                    }
                }
                tx.commit().map_err(tokio_rusqlite::Error::Rusqlite)?;
                Ok(())
            })
            .await
        {
            eprintln!("[WARN] failed to commit chain history batch transaction: {e}");
        }
    }

    /// Return up to `limit` history entries for a given chain, ordered newest first.
    pub async fn get_chain_history(
        &self,
        cluster_name: &str,
        chain_id: u32,
        limit: usize,
        offset: usize,
    ) -> Vec<ChainHistoryEntry> {
        let cluster_name = cluster_name.to_string();
        self.db
            .call(move |conn| {
                let mut stmt = conn
                    .prepare(
                        "SELECT id, cluster_name, chain_id, chain_version, targets_json, \
                         recorded_at FROM chain_history \
                         WHERE cluster_name = ?1 AND chain_id = ?2 \
                         ORDER BY recorded_at DESC LIMIT ?3 OFFSET ?4",
                    )
                    .map_err(tokio_rusqlite::Error::Rusqlite)?;
                let rows = stmt
                    .query_map(
                        rusqlite::params![cluster_name, chain_id, limit as i64, offset as i64],
                        |row| {
                            Ok(ChainHistoryEntry {
                                chain_version: row.get::<_, i64>(3)? as u32,
                                targets_json: row.get(4)?,
                                recorded_at: row.get(5)?,
                            })
                        },
                    )
                    .map_err(tokio_rusqlite::Error::Rusqlite)?;
                Ok(rows.filter_map(|r| r.ok()).collect())
            })
            .await
            .unwrap_or_default()
    }

    /// Return the set of chain IDs that have more than one recorded history
    /// entry for a given cluster.
    pub async fn get_changed_chain_ids(
        &self,
        cluster_name: &str,
    ) -> std::collections::HashSet<u32> {
        let cluster_name = cluster_name.to_string();
        self.db
            .call(move |conn| {
                let mut stmt = conn
                    .prepare(
                        "SELECT chain_id FROM chain_history \
                         WHERE cluster_name = ?1 \
                         GROUP BY chain_id HAVING COUNT(*) > 1",
                    )
                    .map_err(tokio_rusqlite::Error::Rusqlite)?;
                let rows = stmt
                    .query_map(rusqlite::params![cluster_name], |row| {
                        row.get::<_, i64>(0).map(|v| v as u32)
                    })
                    .map_err(tokio_rusqlite::Error::Rusqlite)?;
                Ok(rows.filter_map(|r| r.ok()).collect())
            })
            .await
            .unwrap_or_default()
    }

    /// Return the total count of history entries for a given chain.
    pub async fn count_chain_history(&self, cluster_name: &str, chain_id: u32) -> usize {
        let cluster_name = cluster_name.to_string();
        self.db
            .call(move |conn| {
                conn.query_row(
                    "SELECT COUNT(*) FROM chain_history \
                     WHERE cluster_name = ?1 AND chain_id = ?2",
                    rusqlite::params![cluster_name, chain_id],
                    |row| row.get::<_, i64>(0),
                )
                .map_err(tokio_rusqlite::Error::Rusqlite)
            })
            .await
            .unwrap_or(0) as usize
    }

    // -----------------------------------------------------------------------
    // Cache management
    // -----------------------------------------------------------------------

    /// Refresh the cached routing info for a single cluster.
    pub async fn refresh_cluster(&self, cluster: &ClusterInfo) {
        let _refresh = self.refresh_lock.lock().await;
        let clusters = self.list_clusters().await;
        self.sync_disk_alert_clusters().await;
        // The configuration may have changed while this refresh waited for the lock.
        if let Some(cluster) = clusters.iter().find(|current| current.name == cluster.name) {
            self.refresh_cluster_inner(cluster).await;
        }
    }

    async fn refresh_cluster_inner(&self, cluster: &ClusterInfo) {
        let client =
            hf3fs_client::MgmtdClient::new(cluster.endpoints.clone(), cluster.name.clone())
                .with_auth(cluster.auth_token.clone());

        // Fetch routing info and client sessions concurrently.
        let (result, sessions_result) =
            futures::future::join(client.get_routing_info(0), client.list_client_sessions()).await;

        let now_str = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
        let now_instant = std::time::Instant::now();
        let cluster_name = cluster.name.clone();

        let mut caches = self.caches.write().await;

        let make_empty = || CachedClusterData {
            info: None,
            version_since: String::new(),
            last_success: None,
            last_success_str: String::new(),
            last_attempt: String::new(),
            last_error: None,
            chain_versions: HashMap::new(),
            space_info: HashMap::new(),
            client_sessions: None,
            gc_disk_status: HashMap::new(),
            gc_chain_index: HashMap::new(),
            chunk_engine_usage: HashMap::new(),
            meta_config: None,
            storage_qos_config: None,
            health: std::sync::OnceLock::new(),
        };

        // Collect chain history records to persist after releasing the write lock.
        let mut history_records: Vec<(String, u32, u32, Vec<ChainTargetSnapshot>, String)> =
            Vec::new();

        // Collect storage node endpoints for space_info polling.
        let mut storage_endpoints: Vec<(u32, String, String, hf3fs_client::NodeStatus)> =
            Vec::new();
        // Collect GC worker endpoints for gc_disk_status polling: (node_id, endpoint, hostname).
        let mut gc_endpoints: Vec<(u32, String, String)> = Vec::new();
        // A serving META node whose AppInfo renders the META config template for
        // this cluster. Taken from the unfiltered routing info so that hiding the
        // node in the UI does not disable the META config snapshot.
        let meta_render_node: Option<hf3fs_client::NodeInfo> = result
            .as_ref()
            .ok()
            .and_then(|rsp| rsp.info.as_ref())
            .and_then(crate::meta_config::render_meta_node)
            .cloned();
        // A serving STORAGE node whose AppInfo renders the Storage config
        // template for the per-disk QoS rules (also taken unfiltered).
        let storage_render_node: Option<hf3fs_client::NodeInfo> = result
            .as_ref()
            .ok()
            .and_then(|rsp| rsp.info.as_ref())
            .and_then(|info| {
                crate::meta_config::select_render_node(info, hf3fs_client::NodeType::Storage)
            })
            .cloned();
        // Set inside the successful-routing-info branch below.
        let mut meta_config_due = false;
        let mut qos_config_due = false;

        match result {
            Ok(rsp) => {
                let entry = caches
                    .entry(cluster_name.clone())
                    .or_insert_with(make_empty);
                if let Some(mut info) = rsp.info {
                    meta_config_due = entry
                        .meta_config
                        .as_ref()
                        .map_or(true, |snapshot| !snapshot.is_fresh(now_instant));
                    qos_config_due = entry
                        .storage_qos_config
                        .as_ref()
                        .map_or(true, |snapshot| !snapshot.is_fresh(now_instant));
                    // Apply the node / chain / target filters up front so
                    // downstream views only ever see filtered routing info.
                    filter_routing_info(
                        &mut info,
                        &cluster.filter_nodes,
                        &cluster.chain_filter_prefix,
                        &cluster.target_filter_prefix,
                    );

                    // Check if the routing_info_version changed.
                    let version_changed = entry
                        .info
                        .as_ref()
                        .map(|old| old.routing_info_version != info.routing_info_version)
                        .unwrap_or(true);
                    if version_changed {
                        entry.version_since = now_str.clone();
                    }
                    // The derived status index belongs to the previous snapshot
                    // and is never valid for this one: besides the chain/target
                    // states (which the routing-info version covers) it derives
                    // the recovery progress from the hot target `used_size`,
                    // which heartbeats update *without* bumping the version.
                    // Drop it on every stored snapshot so the next request
                    // rebuilds it from the fresh used sizes.
                    entry.health = std::sync::OnceLock::new();

                    // Detect per-chain version changes.
                    for (k, chain) in &info.chains {
                        let cid: u32 = k.parse().unwrap_or(0);
                        let new_ver = chain.chain_version;
                        let old_ver = entry.chain_versions.get(&cid).copied();
                        if old_ver.map(|v| v != new_ver).unwrap_or(true) {
                            let snapshots: Vec<ChainTargetSnapshot> = chain
                                .targets
                                .iter()
                                .map(|t| ChainTargetSnapshot {
                                    target_id: t.target_id,
                                    public_state: public_state_str(&t.public_state).to_string(),
                                })
                                .collect();
                            history_records.push((
                                cluster_name.clone(),
                                cid,
                                new_ver,
                                snapshots,
                                now_str.clone(),
                            ));
                        }
                    }

                    // Update the per-chain version map.
                    entry.chain_versions = info
                        .chains
                        .iter()
                        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v.chain_version))
                        .collect();

                    // Collect storage node endpoints for space_info polling.
                    for (node_id_str, node_info) in &info.nodes {
                        if node_info.node_type != hf3fs_client::NodeType::Storage {
                            continue;
                        }
                        let node_id: u32 = node_id_str.parse().unwrap_or(0);
                        let endpoint = node_info
                            .app
                            .service_groups
                            .iter()
                            .find(|sg| sg.services.iter().any(|s| s == "StorageSerde"))
                            .and_then(|sg| sg.endpoints.first())
                            .map(|ep| normalize_endpoint(ep));
                        if let Some(ep) = endpoint {
                            storage_endpoints.push((
                                node_id,
                                ep,
                                node_info.app.hostname.clone(),
                                node_info.status,
                            ));
                        }
                    }

                    // Collect GC worker endpoints for getDiskStatus polling.
                    for (node_id_str, node_info) in &info.nodes {
                        if node_info.node_type != hf3fs_client::NodeType::GcWorker {
                            continue;
                        }
                        let node_id: u32 = node_id_str.parse().unwrap_or(0);
                        let endpoint = node_info
                            .app
                            .service_groups
                            .iter()
                            .find(|sg| sg.services.iter().any(|s| s == "GcWorkerSerde"))
                            .and_then(|sg| sg.endpoints.first())
                            .map(|ep| normalize_endpoint(ep));
                        if let Some(ep) = endpoint {
                            gc_endpoints.push((node_id, ep, node_info.app.hostname.clone()));
                        }
                    }

                    entry.info = Some(info);
                }
                entry.last_success = Some(now_instant);
                entry.last_success_str = now_str.clone();
                entry.last_attempt = now_str.clone();
                entry.last_error = None;
            }
            Err(e) => {
                let entry = caches
                    .entry(cluster_name.clone())
                    .or_insert_with(make_empty);
                entry.last_attempt = now_str.clone();
                entry.last_error = Some(e.to_string());
            }
        }

        // Retain the last disk flags, but mark data stale when polling is skipped.
        let polled_storage_nodes: HashSet<_> = storage_endpoints
            .iter()
            .filter(|(_, _, _, status)| *status != hf3fs_client::NodeStatus::HeartbeatFailed)
            .map(|(id, _, _, _)| *id)
            .collect();
        if let Some(entry) = caches.get_mut(&cluster_name) {
            for (node_id, usage) in &mut entry.chunk_engine_usage {
                if !polled_storage_nodes.contains(node_id) {
                    usage.last_error = Some(
                        "Chunk engine polling skipped: routing info or storage endpoint unavailable, or node heartbeat failed."
                            .to_string(),
                    );
                }
            }
        }

        // Release the write lock before doing I/O.
        drop(caches);

        // Refresh the rendered META config snapshot (balanced-chain-allocator
        // thresholds shown in the dashboard Space column) when stale. The render
        // context comes from a META node, so this only runs while routing info is
        // available; an RPC or render failure is cached in the snapshot and only
        // hides one dashboard line.
        if meta_config_due {
            if let Some(node) = meta_render_node.as_ref() {
                let snapshot =
                    crate::meta_config::fetch_snapshot(&client, &cluster.name, node).await;
                if let Some(error) = snapshot.last_error.as_deref() {
                    eprintln!(
                        "[WARN] META config snapshot failed for cluster {}: {error}",
                        cluster.name
                    );
                }
                let mut caches = self.caches.write().await;
                if let Some(entry) = caches.get_mut(&cluster.name) {
                    entry.meta_config = Some(snapshot);
                }
            }
        }

        // Refresh the rendered Storage config snapshot (per-disk QoS rules)
        // when stale, using a serving STORAGE node's AppInfo.
        if qos_config_due {
            if let Some(node) = storage_render_node.as_ref() {
                let snapshot =
                    crate::qos_config::fetch_snapshot(&client, &cluster.name, node).await;
                if let Some(error) = snapshot.last_error.as_deref() {
                    eprintln!(
                        "[WARN] Storage QoS config snapshot failed for cluster {}: {error}",
                        cluster.name
                    );
                }
                let mut caches = self.caches.write().await;
                if let Some(entry) = caches.get_mut(&cluster.name) {
                    entry.storage_qos_config = Some(snapshot);
                }
            }
        }

        // Persist chain history records outside the write-lock.
        if !history_records.is_empty() {
            self.record_chain_history_batch(history_records).await;
        }

        // Poll space_info from all non-failed storage nodes concurrently.
        if !storage_endpoints.is_empty() {
            let auth_token = cluster.node_auth_token().to_string();
            let now_str2 = now_str.clone();
            let results: Vec<(u32, String, String, Result<hf3fs_client::SpaceInfoRsp, _>)> = {
                let futs: Vec<_> = storage_endpoints
                    .iter()
                    .filter(|(_, _, _, status)| {
                        !matches!(status, hf3fs_client::NodeStatus::HeartbeatFailed)
                    })
                    .map(|(node_id, endpoint, hostname, _status)| {
                        let ep = endpoint.clone();
                        let auth = auth_token.clone();
                        let nid = *node_id;
                        let hn = hostname.clone();
                        async move {
                            let node_client = hf3fs_client::NodeClient::with_shared_http(
                                self.http.clone(),
                                ep.clone(),
                            )
                            .with_auth(auth);
                            let rsp = node_client.space_info().await;
                            (nid, ep, hn, rsp)
                        }
                    })
                    .collect();
                futures::future::join_all(futs).await
            };

            let mut caches = self.caches.write().await;
            if let Some(entry) = caches.get_mut(&cluster_name) {
                for (node_id, _, _, result) in results {
                    let space_entry = StorageNodeSpaceInfo {
                        disks: match &result {
                            Ok(rsp) => rsp.space_infos.clone(),
                            Err(_) => Vec::new(),
                        },
                        fetched_at: now_str2.clone(),
                        last_error: result
                            .err()
                            .map(|e: hf3fs_client::ClientError| e.to_string()),
                    };
                    entry.space_info.insert(node_id, space_entry);
                }
            }
        }

        // Store client sessions result.
        {
            let mut caches = self.caches.write().await;
            if let Some(entry) = caches.get_mut(&cluster_name) {
                match sessions_result {
                    Ok(rsp) => entry.client_sessions = Some(rsp),
                    Err(e) => {
                        eprintln!(
                            "[WARN] listClientSessions failed for cluster {}: {e}",
                            cluster_name
                        );
                        if entry.client_sessions.is_none() {
                            entry.client_sessions = Some(hf3fs_client::ListClientSessionsRsp {
                                sessions: Vec::new(),
                                bootstrapping: false,
                            });
                        }
                    }
                }
            }
        }

        // Poll chunkEngineUsage from all non-failed storage nodes concurrently.
        if !storage_endpoints.is_empty() {
            let auth_token = cluster.node_auth_token().to_string();
            let now_str_ce = now_str.clone();
            let ce_results: Vec<(u32, Result<hf3fs_client::ChunkEngineUsageRsp, _>)> = {
                let futs: Vec<_> = storage_endpoints
                    .iter()
                    .filter(|(_, _, _, status)| {
                        !matches!(status, hf3fs_client::NodeStatus::HeartbeatFailed)
                    })
                    .map(|(node_id, endpoint, _hostname, _status)| {
                        let ep = endpoint.clone();
                        let auth = auth_token.clone();
                        let nid = *node_id;
                        async move {
                            let client =
                                hf3fs_client::NodeClient::with_shared_http(self.http.clone(), ep)
                                    .with_auth(auth);
                            let rsp = client.chunk_engine_usage().await;
                            (nid, rsp)
                        }
                    })
                    .collect();
                futures::future::join_all(futs).await
            };
            let mut caches = self.caches.write().await;
            if let Some(entry) = caches.get_mut(&cluster_name) {
                for (node_id, result) in ce_results {
                    entry
                        .chunk_engine_usage
                        .entry(node_id)
                        .or_default()
                        .record_result(result, &now_str_ce);
                }
            }
        }

        // Observe a complete chunk-engine polling pass, never a partially updated cache.
        self.record_disk_alerts(&cluster_name).await;

        // Poll getDiskStatus from all GC worker nodes concurrently.
        if !gc_endpoints.is_empty() {
            let auth_token = cluster.node_auth_token().to_string();
            let now_str_gc = now_str.clone();
            let gc_results: Vec<(
                u32,
                String,
                String,
                Result<hf3fs_client::GetDiskStatusRsp, _>,
            )> = {
                let futs: Vec<_> = gc_endpoints
                    .iter()
                    .map(|(node_id, endpoint, hostname)| {
                        let ep = endpoint.clone();
                        let auth = auth_token.clone();
                        let nid = *node_id;
                        let hn = hostname.clone();
                        async move {
                            let node_client = hf3fs_client::NodeClient::with_shared_http(
                                self.http.clone(),
                                ep.clone(),
                            )
                            .with_auth(auth);
                            let rsp = node_client.get_disk_status(vec![]).await;
                            (nid, ep, hn, rsp)
                        }
                    })
                    .collect();
                futures::future::join_all(futs).await
            };

            let mut caches = self.caches.write().await;
            if let Some(entry) = caches.get_mut(&cluster_name) {
                for (node_id, _, _, result) in gc_results {
                    let gc_entry = GcNodeDiskStatus {
                        disks: match &result {
                            Ok(rsp) => rsp.disks.clone(),
                            Err(_) => Vec::new(),
                        },
                        fetched_at: now_str_gc.clone(),
                        last_error: result
                            .err()
                            .map(|e: hf3fs_client::ClientError| e.to_string()),
                    };
                    entry.gc_disk_status.insert(node_id, gc_entry);
                }

                // Rebuild cluster-wide chain index from all GC worker disks.
                // For each chain_id, keep the entry with the largest total_size
                // (head targets have real scan data; non-head entries have size 0).
                let mut index: HashMap<u32, hf3fs_client::GcChainSummary> = HashMap::new();
                for gcs in entry.gc_disk_status.values() {
                    for disk in &gcs.disks {
                        for chain in &disk.chains {
                            let existing = index.get(&chain.chain_id);
                            if existing
                                .map(|e: &hf3fs_client::GcChainSummary| {
                                    e.total_size < chain.total_size
                                })
                                .unwrap_or(true)
                            {
                                index.insert(chain.chain_id, chain.clone());
                            }
                        }
                    }
                }
                entry.gc_chain_index = index;
            }
        }
    }

    /// Refresh cached routing info for every cluster in config.toml concurrently.
    pub async fn refresh_all_clusters(&self) {
        let _refresh = self.refresh_lock.lock().await;
        let clusters = self.list_clusters().await;
        self.sync_disk_alert_clusters().await;
        let futures: Vec<_> = clusters
            .iter()
            .map(|cluster| self.refresh_cluster_inner(cluster))
            .collect();
        futures::future::join_all(futures).await;
    }

    async fn sync_disk_alert_clusters(&self) {
        // Preserve the last known scope during transient read/parse failures, such
        // as an editor rewriting config.toml. A valid empty configuration still clears it.
        let Ok(content) = tokio::fs::read_to_string(self.config_path()).await else {
            return;
        };
        let Ok(config) = toml::from_str::<AppConfig>(&content) else {
            return;
        };
        let prod_clusters = config
            .clusters
            .iter()
            .filter(|cluster| !cluster.is_test)
            .map(|cluster| cluster.name.clone())
            .collect();
        self.disk_alerts
            .lock()
            .await
            .retain_prod_clusters(&prod_clusters);
    }

    async fn record_disk_alerts(&self, cluster: &str) {
        let summary = {
            let caches = self.caches.read().await;
            caches.get(cluster).and_then(|cache| {
                cache
                    .info
                    .as_ref()
                    .map(|info| summarize_disk_errors(info, &cache.chunk_engine_usage))
            })
        };
        if let Some(summary) = summary {
            // config.toml may also be edited directly while node RPCs are in flight.
            self.sync_disk_alert_clusters().await;
            let detected_at = chrono::Local::now().to_rfc3339();
            self.disk_alerts
                .lock()
                .await
                .observe(cluster, &summary, &detected_at);
        }
    }

    pub async fn get_disk_alerts(
        &self,
        instance: Option<&str>,
        after: Option<u64>,
    ) -> DiskAlertsResponse {
        self.sync_disk_alert_clusters().await;
        self.disk_alerts.lock().await.poll(instance, after)
    }

    // -----------------------------------------------------------------------
    // Configuration management
    // -----------------------------------------------------------------------

    pub async fn get_refresh_interval_secs(&self) -> u64 {
        self.load_config().await.refresh_interval_secs
    }
    /// Static bearer tokens accepted by the `/api/*` endpoints while SSO is
    /// disabled. Empty means "no extra API token gate".
    pub async fn get_api_tokens(&self) -> Vec<String> {
        // The environment variable overrides config.toml so tokens do not have
        // to be stored on disk.
        if let Ok(raw) = std::env::var("HF3FS_WEBUI_API_TOKENS") {
            let tokens: Vec<String> = raw
                .split(',')
                .map(str::trim)
                .filter(|t| !t.is_empty())
                .map(str::to_string)
                .collect();
            if !tokens.is_empty() {
                return tokens;
            }
        }
        self.load_config().await.auth.api_tokens
    }

    pub async fn set_refresh_interval_secs(&self, interval: u64) -> Result<(), String> {
        let config_path = self.config_path();
        let content = tokio::fs::read_to_string(&config_path)
            .await
            .map_err(|e| format!("failed to read config.toml: {}", e))?;
        let mut config = toml::from_str::<AppConfig>(&content)
            .map_err(|e| format!("failed to parse config.toml: {}", e))?;
        config.refresh_interval_secs = interval;
        let toml_str = toml::to_string_pretty(&config)
            .map_err(|e| format!("failed to serialize config: {}", e))?;
        tokio::fs::write(&config_path, toml_str)
            .await
            .map_err(|e| format!("failed to write config.toml: {}", e))?;
        Ok(())
    }
}
