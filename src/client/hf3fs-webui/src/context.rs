use axum::response::{Html, Redirect};
use std::collections::HashMap;
use std::sync::atomic::AtomicU64;
use std::sync::Arc;
use tower_cookies::Cookies;

use crate::components::{self, ClusterNavItem, LayoutContext, RoutingInfoStatus};
use crate::state::{AppState, CachedClusterData};

/// Cookie name used to remember the last-visited cluster.
const CLUSTER_COOKIE: &str = "hf3fs_cluster";

// ---------------------------------------------------------------------------
// WrappedState — shared across all handlers
// ---------------------------------------------------------------------------

pub struct WrappedState {
    pub app: AppState,
    pub base_path: String, // e.g. "" or "/3fs/webui" (no trailing slash)
    pub refresh_interval_secs: Arc<AtomicU64>, // Configurable refresh interval in seconds
    /// Static bearer tokens accepted by `/api/*` while SSO is disabled.
    /// Loaded once at startup (config.toml `[auth] api_tokens` or
    /// `HF3FS_WEBUI_API_TOKENS`); empty means no extra token gate.
    pub api_tokens: Vec<String>,
}

// ---------------------------------------------------------------------------
// Simple request context (for global pages that don't need a cluster)
// ---------------------------------------------------------------------------

pub struct RequestContext {
    pub cluster_list: Vec<ClusterNavItem>,
    /// Pre-computed default cluster prefix for sidebar links on global pages.
    /// E.g. `"{base_path}/{cluster_name}"` or empty if no clusters exist.
    pub default_cluster_prefix: String,
    /// Whether SSO sign-in is enabled for this deployment.
    pub sso_enabled: bool,
    /// Display name of the signed-in SSO user, when there is one.
    pub sso_user: Option<String>,
}

pub async fn build_simple_context(
    state: &AppState,
    cookies: &Cookies,
    base_path: &str,
) -> RequestContext {
    let clusters = state.list_clusters().await;
    let cache = state.caches.read().await;
    let cluster_list: Vec<ClusterNavItem> = clusters
        .iter()
        .map(|c| ClusterNavItem {
            name: c.name.clone(),
            is_test: c.is_test,
            media_kind: cache
                .get(&c.name)
                .and_then(|entry| crate::state::space_media_majority(&entry.space_info)),
        })
        .collect();
    drop(cache);
    let default_cluster_prefix = match resolve_default_cluster(cookies, &cluster_list) {
        Some(name) => format!("{}/{}", base_path, name),
        None => String::new(),
    };
    let sso_user =
        crate::sso::session_from_cookies(cookies, state).map(|session| session.display_name());
    RequestContext {
        cluster_list,
        default_cluster_prefix,
        sso_enabled: state.sso.enabled(),
        sso_user,
    }
}

/// Resolve a default cluster name for sidebar navigation on global pages.
/// Priority: (1) `hf3fs_cluster` cookie value if it matches a known cluster,
/// (2) first cluster in the list, (3) None.
pub fn resolve_default_cluster(
    cookies: &Cookies,
    cluster_list: &[ClusterNavItem],
) -> Option<String> {
    if let Some(cookie) = cookies.get(CLUSTER_COOKIE) {
        let name = cookie.value().to_string();
        if cluster_list.iter().any(|c| c.name == name) {
            return Some(name);
        }
    }
    cluster_list.first().map(|c| c.name.clone())
}

// ---------------------------------------------------------------------------
// LayoutContext builders
// ---------------------------------------------------------------------------

/// Build a LayoutContext for a cluster-scoped page.
/// `cluster_prefix_owned` should be the pre-computed `"{base_path}/{cluster_name}"` string.
#[allow(clippy::too_many_arguments)]
pub fn make_ctx<'a>(
    title: &'a str,
    active_page: &'a str,
    cluster_name: Option<&'a str>,
    clusters: &'a [ClusterNavItem],
    routing_status: Option<RoutingInfoStatus>,
    current_path: &'a str,
    rctx: &RequestContext,
    base_path: &'a str,
    cluster_prefix: &'a str,
) -> LayoutContext<'a> {
    LayoutContext {
        title,
        active_page,
        cluster_name,
        clusters,
        sso_enabled: rctx.sso_enabled,
        sso_user: rctx.sso_user.clone(),
        routing_status,
        current_path,
        show_cluster_selector: true,
        base_path,
        cluster_prefix,
        default_cluster_prefix: cluster_prefix,
        topbar_extra: None,
    }
}

/// Build a LayoutContext for a global/management page (no cluster selector).
pub fn make_mgmt_ctx<'a>(
    title: &'a str,
    active_page: &'a str,
    clusters: &'a [ClusterNavItem],
    current_path: &'a str,
    rctx: &RequestContext,
    base_path: &'a str,
    default_cluster_prefix: &'a str,
) -> LayoutContext<'a> {
    LayoutContext {
        title,
        active_page,
        cluster_name: None,
        clusters,
        sso_enabled: rctx.sso_enabled,
        sso_user: rctx.sso_user.clone(),
        routing_status: None,
        current_path,
        show_cluster_selector: false,
        base_path,
        cluster_prefix: "",
        default_cluster_prefix,
        topbar_extra: None,
    }
}

// ---------------------------------------------------------------------------
// Redirect helper
// ---------------------------------------------------------------------------

pub fn redirect_to(state: &WrappedState, path: &str) -> Redirect {
    Redirect::to(&components::prefixed(&state.base_path, path))
}

// ---------------------------------------------------------------------------
// Build RoutingInfoStatus from CachedClusterData
// ---------------------------------------------------------------------------

pub fn build_routing_status(entry: &CachedClusterData) -> RoutingInfoStatus {
    let is_stale = entry
        .last_success
        .map(|t| t.elapsed() > std::time::Duration::from_secs(30))
        .unwrap_or(true);
    RoutingInfoStatus {
        version: entry
            .info
            .as_ref()
            .map(|i| i.routing_info_version)
            .unwrap_or(0),
        version_since: entry.version_since.clone(),
        last_success: entry.last_success_str.clone(),
        is_stale: is_stale && entry.info.is_some(),
        last_error: entry.last_error.clone(),
    }
}

/// Read the cached routing-info status for one cluster. Takes the cache read
/// lock briefly and returns an owned snapshot so callers never hold the lock
/// across an await.
pub async fn routing_status_for(state: &AppState, cluster: &str) -> Option<RoutingInfoStatus> {
    let cache = state.caches.read().await;
    cache.get(cluster).map(build_routing_status)
}

// ---------------------------------------------------------------------------
// Generic handler for cluster-scoped info pages
// ---------------------------------------------------------------------------

/// Resolve a cluster by name (from path param) and render a cluster-scoped
/// info page. The render function receives a LayoutContext (with cluster_prefix
/// set) and the routing info.
#[allow(clippy::too_many_arguments)]
pub async fn with_cluster_info<F>(
    state: &WrappedState,
    cookies: &Cookies,
    cluster_name: &str,
    _params: &HashMap<String, String>,
    title: &str,
    active_page: &str,
    page_segment: &str,
    render_fn: F,
) -> Html<String>
where
    F: FnOnce(&LayoutContext, &hf3fs_client::RoutingInfo) -> String,
{
    let rctx = build_simple_context(&state.app, cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = if page_segment.is_empty() {
        cluster_prefix_owned.clone()
    } else {
        format!("{}/{}", cluster_prefix_owned, page_segment)
    };

    // Remember the last-visited cluster in a cookie for sidebar navigation
    // on global pages (e.g. /dashboard).
    let cookie = tower_cookies::Cookie::build((CLUSTER_COOKIE, cluster_name.to_string()))
        .path("/")
        .http_only(true);
    cookies.add(cookie.into());

    match state.app.get_cluster_by_name(cluster_name).await {
        None => {
            let ctx = make_ctx(
                title,
                active_page,
                Some(cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            let content = format!(
                r#"<div class="header">
  <h1>Cluster Not Found</h1>
  <div class="meta">Cluster <strong>{}</strong> does not exist. <a href="{}">Manage clusters</a>.</div>
</div>"#,
                components::html_escape(cluster_name),
                components::prefixed(bp, "/settings"),
            );
            Html(components::layout(&ctx, &content))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let ctx = make_ctx(
                        title,
                        active_page,
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );
                    Html(render_fn(&ctx, info))
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        active_page,
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );
                    Html(components::error_page(&ctx, err_msg))
                }
            }
        }
    }
}
